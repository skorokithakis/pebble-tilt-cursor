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
ABS_CENTER = (ABS_MIN + ABS_MAX) // 2
TILT_RANGE_DEGREES = 30.0
SMOOTHING_FACTOR = 0.25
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


def position_for_offset(offset_degrees: float) -> int:
    normalized_offset = max(-1.0, min(1.0, offset_degrees / TILT_RANGE_DEGREES))
    return round(ABS_MIN + (normalized_offset + 1.0) / 2.0 * (ABS_MAX - ABS_MIN))


class CursorController:
    def __init__(self, device: UInput) -> None:
        self.device = device
        self.smoothed_gravity: Vector | None = None
        self.center_frame: tuple[Vector, Vector] | None = None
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
            if self.smoothed_gravity is not None:
                self.center_frame = build_gravity_frame(self.smoothed_gravity)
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
        unit = normalized((x, y, z))
        if self.smoothed_gravity is None:
            self.smoothed_gravity = unit
        else:
            previous = self.smoothed_gravity
            self.smoothed_gravity = (
                previous[0] + SMOOTHING_FACTOR * (unit[0] - previous[0]),
                previous[1] + SMOOTHING_FACTOR * (unit[1] - previous[1]),
                previous[2] + SMOOTHING_FACTOR * (unit[2] - previous[2]),
            )

        if self.center_frame is None:
            self.center_frame = build_gravity_frame(self.smoothed_gravity)

        side, vertical = self.center_frame
        gravity = normalized(self.smoothed_gravity)
        roll_offset = tilt_offset_degrees(gravity, side)
        pitch_offset = tilt_offset_degrees(gravity, vertical)

        if SWAP_AXES:
            roll_offset, pitch_offset = pitch_offset, roll_offset
        if INVERT_X:
            roll_offset = -roll_offset
        if INVERT_Y:
            pitch_offset = -pitch_offset

        if self.frozen:
            return

        self.device.write(
            ecodes.EV_ABS,
            ecodes.ABS_X,
            position_for_offset(roll_offset),
        )
        self.device.write(
            ecodes.EV_ABS,
            ecodes.ABS_Y,
            position_for_offset(pitch_offset),
        )
        self.device.syn()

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


async def main(port: int, token: str, verbose: bool) -> None:
    controller = CursorController(create_device())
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--token", required=True)
    parser.add_argument("--verbose", action="store_true")
    arguments = parser.parse_args()
    if not arguments.token:
        parser.error("--token must not be empty")
    asyncio.run(main(arguments.port, arguments.token, arguments.verbose))
