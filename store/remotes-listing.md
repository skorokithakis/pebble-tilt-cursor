# Remotes listing

- Name: Tilt Cursor
- Category: Remotes
- Platform: Gabbro (Pebble Round 2)
- Short blurb: Use a Pebble Round 2 as an absolute mouse for a Linux Wayland desktop.
- Setup link: https://github.com/skorokithakis/pebble-tilt-cursor#setup
- Source: https://github.com/skorokithakis/pebble-tilt-cursor
- License: AGPL-3.0-or-later

## Description

Tilt your Pebble Round 2 to move the pointer on your Linux Wayland desktop. Press Select to set a comfortable wrist angle as center. Return to that angle and the pointer returns to the middle of the screen.

You need an Android phone and a separate desktop receiver. Set up the receiver before opening the watch app. If you installed Tilt Cursor from the store, follow only desktop steps 1 and 2 in the setup guide (enable `uinput` and run the receiver) and skip the watch build and sideload steps: https://github.com/skorokithakis/pebble-tilt-cursor#setup

In the Pebble phone app, open Tilt Cursor settings and enter the desktop address, port (default 8765) and receiver token. Use a trusted local network. The phone sends the token without encryption, so choose one you don't use elsewhere.

If the desktop or phone link is down, the watch shows "Desktop offline" or "Phone offline" and stops sending until it reconnects.

Controls:

- Tilt: move the pointer. The ball on the watch shows the current tilt direction.
- Tap: left-click.
- Touch and hold for 250 ms, then tilt and lift: drag with the left button. The ball turns green while the left button is held.
- Swipe in any direction before the 250 ms hold completes to right-click. Slide, hold, then tilt to drag with the right button. The ball turns orange while the right button is held.
- Select: set the current watch angle as the new center.

## Store assets

- `store/icon-80.png`: store icon, 80x80
- `store/icon-144.png`: store icon, 144x144
- `store/gabbro_neutral.png`: neutral state, 260x260
- `store/gabbro_tilted.png`: tilted state, 260x260
- `store/gabbro_pressed.png`: left button held, 260x260
- `store/gabbro_pressed_right.png`: right button held, 260x260
- `store/gabbro_tilt.gif`: animated tilt preview, 260x260, 40 frames
