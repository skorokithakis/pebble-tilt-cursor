# Pebble tilt cursor

Use a Pebble Round 2 watch as an absolute pointer for a Linux Wayland desktop. Tilt the watch to move the cursor, tap the screen for clicks and drags, and press Select to re-center.

The mapping is absolute, like a joystick held at an angle: each tilt angle relative to the center you set corresponds to one screen position, so returning the watch to center returns the cursor to the middle of the screen. The Round 2 has no gyroscope; tilt comes from the accelerometer measuring gravity, so rotation around the vertical axis (yaw) is not used.

## Architecture

```
watch app (C) --AppMessage--> PebbleKit JS --WebSocket--> desktop/pebble-cursor.py --> uinput absolute mouse
```

The watch app samples the accelerometer at 100 Hz, averages batches of 5, and sends the averages about 20 times per second. It reads raw touch events and sends accelerometer samples and touch-derived button events to the phone over AppMessage. PebbleKit JS converts each message to JSON and forwards it over WebSocket, and sends the WebSocket relay state back to the watch. The watch only sends samples and input while the relay state is connected and the phone is reachable; otherwise it keeps the local display working and probes the phone with a hello message on a bounded backoff. The desktop script turns the tilt offsets from the calibrated gravity vector into a target cursor position on a virtual `uinput` device, which udev and libinput classify as an absolute mouse rather than a graphics tablet, and updates the cursor toward that target at about 120 Hz with time-based smoothing so Bluetooth delivery bursts do not make the cursor step. It maps clicks and drags to left and right mouse buttons.

## Setup

### 1. Enable `uinput` on the desktop

Load the module:

```
sudo modprobe uinput
```

To load it at boot:

```
echo uinput | sudo tee /etc/modules-load.d/uinput.conf
```

Give your user access to `/dev/uinput` through a dedicated `uinput` group. Create `/etc/udev/rules.d/99-uinput.rules` with:

```
KERNEL=="uinput", GROUP="uinput", MODE="0660"
```

Then create the group, add yourself to it, and reload udev (log out and back in afterwards):

```
sudo groupadd --system uinput
sudo usermod -aG uinput "$USER"
sudo udevadm control --reload-rules
sudo udevadm trigger
```

### 2. Run the desktop receiver

```
./desktop/pebble-cursor.py --token <token>
```

`uv` installs the Python dependencies on first run. The script listens on `0.0.0.0:8765`; pass `--port <port>` to change the port. `--token` is required and must not be empty: clients must connect to `ws://<desktop-ip>:8765/?token=<token>`, and connections with a missing or different token are rejected with HTTP 403 at the handshake. Plain `ws://` sends the token in clear text, so use this on trusted networks only. Pass `--tilt-range <degrees>` and `--smoothing-ms <ms>` to tune sensitivity and smoothing without editing the script, and `--verbose` to print the number of accelerometer messages received per second.

### 3. Build and install the watch app

Build the watch app from the `watch/` directory and install it on the phone:

```
cd watch
pebble build
pebble install --phone <phone-ip>
```

Or, through the CloudPebble connection: `pebble install --cloudpebble`.

Make sure Developer Connection is enabled in the Pebble mobile app. To try it in the emulator instead, use `pebble install --emulator gabbro`.

In the Pebble phone app, open the app's settings (gear icon) and enter:

- **Host**: the desktop's LAN IP address.
- **Port**: the desktop receiver's port (default 8765).
- **Token**: the same token you pass to `--token`.

The settings are stored on the phone and the app reconnects immediately after saving. Until host and token are set, the app does not try to connect.

Keep the watch app open while using it: it must be in the foreground for accelerometer and touch events to reach the desktop.

## Usage

- Tilt the watch to move the cursor. The first accelerometer sample sets the center, so the cursor starts in the middle of the screen.
- Press **Up** or **Down** to rotate the tilt mapping 90° clockwise or counterclockwise. The rotation is saved across launches and shown below the title.
- Press **Select** to make the current orientation the new center. Recentering keeps the selected rotation.
- Tap the screen to left-click.
- Touch and hold for 250 ms without moving, then tilt and lift, to drag with the left button.
- Slide your finger more than 25 px for a right click; slide, hold and tilt to drag with the right button.

## Offline behaviour

While the desktop receiver is unreachable or the phone connection is down, the watch shows `Desktop offline` or `Phone offline` instead of the input hints. Tilt display, Up/Down rotation and Select recenter continue to work locally, but accelerometer samples, taps, swipes, holds and Select presses are not sent or queued. The watch returns Bluetooth to normal sniff power while offline, and dropping offline input avoids replaying stale clicks and preserves battery life.

The watch sends only a hello probe while offline, backing off from 1 s to a 10 s cap and resetting when the link comes up. PebbleKit JS replies with the current relay state; if its WebSocket is down, it reconnects with the same 1 s to 10 s backoff and resets the delay when the socket opens. After 3 s without a message from the watch, PebbleKit JS closes the socket and waits for the next watch message before reconnecting. A send that stays in flight for more than 2 s without a callback also marks the link down. Back closes the app at any time.

## Tuning

Constants at the top of `desktop/pebble-cursor.py`:

| Constant | Meaning |
| --- | --- |
| `HOST`, `DEFAULT_PORT` | WebSocket listen address and port. |
| `ABS_MIN`, `ABS_MAX` | Logical range of the absolute mouse axes. The compositor maps this to the desktop. |
| `ABS_CENTER` | Middle value of the absolute mouse range, used for the initial cursor position. |
| `TILT_RANGE_DEGREES` | Tilt offset from center, in degrees, that covers half the screen along each axis. The cursor clamps at the edges. Overridable with `--tilt-range`. |
| `SMOOTHING_MS` | Time constant, in milliseconds, of the exponential smoothing that moves the cursor toward its target. Lower is more responsive, higher is smoother. Overridable with `--smoothing-ms`. |
| `OUTPUT_INTERVAL_SECONDS` | Interval between cursor updates from the output loop (about 120 Hz), independent of the accelerometer message rate. |
| `MIN_ACCEL_LENGTH` | Accelerometer samples shorter than this (in milli-g) are ignored, keeping the previous calibration and target state. |
| `SWAP_AXES` | Swap the pitch and roll axes if the watch is held sideways. |
| `INVERT_X`, `INVERT_Y` | Invert either cursor axis. |
| `BUTTON_CODES` | Button names from the wire protocol mapped to Linux key codes. |

The tap/hold timeout (`TOUCH_HOLD_MS`, 250 ms) and slide threshold (`TOUCH_MOVE_THRESHOLD_PX`, 25 px) are constants at the top of `watch/src/c/main.c`.

## License

Copyright (C) 2026 Stavros Korokithakis. Licensed under the GNU Affero General Public License, version 3 or (at your option) any later version. See `LICENSE`.
