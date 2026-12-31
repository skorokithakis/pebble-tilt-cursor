#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: AGPL-3.0-or-later
# /// script
# requires-python = ">=3.11"
# dependencies = [
#     "evdev>=2.0",
#     "websockets>=13",
# ]
# ///

"""Receive Pebble tilt and touch events over WebSocket and drive an absolute pointer."""

import argparse
import asyncio
import hmac
import json
import math
from collections.abc import Awaitable, Callable
from http import HTTPStatus
from typing import Any
from urllib.parse import parse_qs, urlparse

from evdev import AbsInfo, UInput, ecodes
from websockets.asyncio.server import ServerConnection, serve
from websockets.http11 import Request, Response

HOST = "0.0.0.0"
DEFAULT_PORT = 8765

ABS_MIN = 0
ABS_MAX = 65535
ABS_CENTER = (ABS_MIN + ABS_MAX + 1) // 2
TILT_RANGE_DEGREES = 15.0
SMOOTHING_MS = 60.0
OUTPUT_INTERVAL_SECONDS = 1.0 / 120.0
MIN_ACCEL_LENGTH = 100.0

SWAP_AXES = False
INVERT_X = False
INVERT_Y = True

BUTTON_CODES = {
    "left": ecodes.BTN_LEFT,
    "right": ecodes.BTN_RIGHT,
}

Vector = tuple[float, float, float]
EX = (1.0, 0.0, 0.0)
EY = (0.0, 1.0, 0.0)
# Gravity reads z ~ -1000 when the watch lies flat, face up.
UP_GRAVITY = (0.0, 0.0, -1.0)


def create_device() -> UInput:
    capabilities = {
        ecodes.EV_KEY: [ecodes.BTN_LEFT, ecodes.BTN_RIGHT],
        ecodes.EV_ABS: [
            (ecodes.ABS_X, AbsInfo(ABS_CENTER, ABS_MIN, ABS_MAX, 0, 0, 0)),
            (ecodes.ABS_Y, AbsInfo(ABS_CENTER, ABS_MIN, ABS_MAX, 0, 0, 0)),
        ],
    }
    device = UInput(capabilities, name="pebble-cursor", bustype=ecodes.BUS_VIRTUAL)
    device.write(ecodes.EV_ABS, ecodes.ABS_X, ABS_CENTER)
    device.write(ecodes.EV_ABS, ecodes.ABS_Y, ABS_CENTER)
    device.syn()
    return device


def dot(first: Vector, second: Vector) -> float:
    return first[0] * second[0] + first[1] * second[1] + first[2] * second[2]


def cross(first: Vector, second: Vector) -> Vector:
    return (
        first[1] * second[2] - first[2] * second[1],
        first[2] * second[0] - first[0] * second[2],
        first[0] * second[1] - first[1] * second[0],
    )


def normalized(vector: Vector) -> Vector:
    length = math.sqrt(dot(vector, vector))
    return (vector[0] / length, vector[1] / length, vector[2] / length)


def rotate(vector: Vector, axis: Vector, angle: float) -> Vector:
    cos_angle = math.cos(angle)
    sin_angle = math.sin(angle)
    axis_projection = dot(axis, vector) * (1.0 - cos_angle)
    rotated_axis = cross(axis, vector)
    return (
        vector[0] * cos_angle + rotated_axis[0] * sin_angle + axis[0] * axis_projection,
        vector[1] * cos_angle + rotated_axis[1] * sin_angle + axis[1] * axis_projection,
        vector[2] * cos_angle + rotated_axis[2] * sin_angle + axis[2] * axis_projection,
    )


def build_gravity_frame(gravity: Vector) -> tuple[Vector, Vector]:
    # Independent per-axis atan2 folds at vertical, so offsets are measured in a frame
    # given by the minimal rotation from the screen-up gravity direction to the calibrated
    # gravity vector, applied to the watch x and y axes. The rotation axis is undefined
    # when the screen faces the ground, which nobody calibrates at.
    center = normalized(gravity)
    axis = cross(UP_GRAVITY, center)
    axis_length = math.sqrt(dot(axis, axis))
    if axis_length < 1e-6:
        axis = EX
    else:
        axis = normalized(axis)
    angle = math.acos(max(-1.0, min(1.0, dot(UP_GRAVITY, center))))
    side = rotate(EX, axis, angle)
    vertical = rotate(EY, axis, angle)
    return side, vertical


def tilt_offset_degrees(gravity: Vector, axis: Vector) -> float:
    component = max(-1.0, min(1.0, dot(gravity, axis)))
    return math.degrees(math.asin(component))


def position_for_offset(offset_degrees: float, tilt_range_degrees: float) -> int:
    normalized_offset = max(-1.0, min(1.0, offset_degrees / tilt_range_degrees))
    return round(ABS_MIN + (normalized_offset + 1.0) / 2.0 * (ABS_MAX - ABS_MIN))


class CursorController:
    def __init__(
        self,
        device: UInput,
        tilt_range_degrees: float,
        smoothing_ms: float,
    ) -> None:
        self.device = device
        self.tilt_range_degrees = tilt_range_degrees
        self.smoothing_seconds = smoothing_ms / 1000.0
        self.latest_gravity: Vector | None = None
        self.center_frame: tuple[Vector, Vector] | None = None
        self.target_position = (float(ABS_CENTER), float(ABS_CENTER))
        self.current_position = (float(ABS_CENTER), float(ABS_CENTER))
        self.written_position = (ABS_CENTER, ABS_CENTER)
        self.frozen = False
        self.held_buttons: set[str] = set()
        self.owner: ServerConnection | None = None
        self.accel_messages = 0

    def claim_ownership(self, connection: ServerConnection) -> None:
        # A phone reconnect may arrive before the old dead connection is noticed, so the
        # newest connection takes over and clears any transient state the old one left.
        self.owner = connection
        self.release_held_buttons()
        self.frozen = False

    def release_ownership(self, connection: ServerConnection) -> None:
        if self.owner is not connection:
            return
        self.release_held_buttons()
        self.frozen = False
        self.owner = None

    def handle_message(self, message: dict[str, Any]) -> None:
        message_type = message["type"]
        if message_type == "accel":
            self.accel_messages += 1
            self.handle_accel(message["x"], message["y"], message["z"])
        elif message_type == "center":
            if self.latest_gravity is not None:
                self.center_frame = build_gravity_frame(self.latest_gravity)
                side, vertical = self.center_frame
                self.update_target(self.latest_gravity, side, vertical)
        elif message_type == "freeze":
            self.frozen = True
        elif message_type == "down":
            self.press_button(message["button"])
            self.frozen = False
        elif message_type == "up":
            self.release_button(message["button"])
        else:
            raise ValueError(f"Unknown message type: {message_type!r}")

    def handle_accel(self, x: int, y: int, z: int) -> None:
        if math.hypot(x, y, z) < MIN_ACCEL_LENGTH:
            return
        gravity = normalized((x, y, z))
        self.latest_gravity = gravity

        if self.center_frame is None:
            self.center_frame = build_gravity_frame(gravity)

        side, vertical = self.center_frame
        self.update_target(gravity, side, vertical)

    def update_target(self, gravity: Vector, side: Vector, vertical: Vector) -> None:
        roll_offset = tilt_offset_degrees(gravity, side)
        pitch_offset = tilt_offset_degrees(gravity, vertical)

        if SWAP_AXES:
            roll_offset, pitch_offset = pitch_offset, roll_offset
        if INVERT_X:
            roll_offset = -roll_offset
        if INVERT_Y:
            pitch_offset = -pitch_offset

        self.target_position = (
            float(position_for_offset(roll_offset, self.tilt_range_degrees)),
            float(position_for_offset(pitch_offset, self.tilt_range_degrees)),
        )

    def advance_output(self, elapsed_seconds: float) -> None:
        if self.frozen:
            return
        alpha = 1.0 - math.exp(-elapsed_seconds / self.smoothing_seconds)
        x = self.current_position[0] + alpha * (
            self.target_position[0] - self.current_position[0]
        )
        y = self.current_position[1] + alpha * (
            self.target_position[1] - self.current_position[1]
        )
        self.current_position = (x, y)
        self.write_position(round(x), round(y))

    async def run_output_loop(self) -> None:
        loop = asyncio.get_running_loop()
        previous_time = loop.time()
        while True:
            await asyncio.sleep(OUTPUT_INTERVAL_SECONDS)
            now = loop.time()
            self.advance_output(now - previous_time)
            previous_time = now

    def write_position(self, x: int, y: int) -> None:
        changed = False
        if x != self.written_position[0]:
            self.device.write(ecodes.EV_ABS, ecodes.ABS_X, x)
            changed = True
        if y != self.written_position[1]:
            self.device.write(ecodes.EV_ABS, ecodes.ABS_Y, y)
            changed = True
        if changed:
            self.device.syn()
            self.written_position = (x, y)

    def press_button(self, button: str) -> None:
        self.device.write(ecodes.EV_KEY, BUTTON_CODES[button], 1)
        self.device.syn()
        self.held_buttons.add(button)

    def release_button(self, button: str) -> None:
        self.device.write(ecodes.EV_KEY, BUTTON_CODES[button], 0)
        self.device.syn()
        self.held_buttons.discard(button)

    def release_held_buttons(self) -> None:
        for button in list(self.held_buttons):
            self.release_button(button)


def create_token_check(
    expected_token: str,
) -> Callable[[ServerConnection, Request], Response | None]:
    expected = expected_token.encode()

    def check_token(connection: ServerConnection, request: Request) -> Response | None:
        query = parse_qs(urlparse(request.path).query)
        provided = query.get("token", [""])[0]
        if not hmac.compare_digest(provided.encode(), expected):
            return connection.respond(HTTPStatus.FORBIDDEN, "Forbidden\n")
        return None

    return check_token


def create_handler(
    controller: CursorController,
) -> Callable[[ServerConnection], Awaitable[None]]:
    async def handler(websocket: ServerConnection) -> None:
        controller.claim_ownership(websocket)
        # The phone often drops off Wi-Fi without a clean close, which makes the
        # iterator raise; a button left held would turn every later move into a drag.
        try:
            async for message in websocket:
                if controller.owner is websocket:
                    controller.handle_message(json.loads(message))
        finally:
            controller.release_ownership(websocket)

    return handler


async def report_accel_rate(controller: CursorController) -> None:
    while True:
        await asyncio.sleep(1)
        print(f"Accel messages/s: {controller.accel_messages}", flush=True)
        controller.accel_messages = 0


async def main(
    port: int,
    token: str,
    verbose: bool,
    tilt_range_degrees: float,
    smoothing_ms: float,
) -> None:
    controller = CursorController(create_device(), tilt_range_degrees, smoothing_ms)
    output_task = asyncio.create_task(controller.run_output_loop())
    try:
        async with serve(
            create_handler(controller),
            HOST,
            port,
            process_request=create_token_check(token),
        ):
            print(f"Listening on ws://{HOST}:{port}")
            if verbose:
                await report_accel_rate(controller)
            else:
                await asyncio.Event().wait()
    finally:
        output_task.cancel()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--token", required=True)
    parser.add_argument("--tilt-range", type=float, default=TILT_RANGE_DEGREES)
    parser.add_argument("--smoothing-ms", type=float, default=SMOOTHING_MS)
    parser.add_argument("--verbose", action="store_true")
    arguments = parser.parse_args()
    if not arguments.token:
        parser.error("--token must not be empty")
    if arguments.tilt_range <= 0:
        parser.error("--tilt-range must be positive")
    if arguments.smoothing_ms <= 0:
        parser.error("--smoothing-ms must be positive")
    asyncio.run(
        main(
            arguments.port,
            arguments.token,
            arguments.verbose,
            arguments.tilt_range,
            arguments.smoothing_ms,
        )
    )
