// SPDX-License-Identifier: AGPL-3.0-or-later
var DEFAULT_PORT = 8765;
var RECONNECT_DELAY_MS = 1000;
var MAX_RECONNECT_DELAY_MS = 10000;
var MIN_ACCEL_LENGTH = 100;
var STATUS_RETRY_DELAY_MS = 500;
var STATUS_MAX_ATTEMPTS = 4;
var IDLE_TIMEOUT_MS = 3000;

var socket = null;
var reconnectTimer = null;
var reconnectDelayMs = RECONNECT_DELAY_MS;
var statusRetryTimer = null;
var statusAttempts = 0;
var statusInFlight = false;
var idle = false;
var idleTimer = null;
var lastWatchMessageAt = 0;
var warnedUnconfigured = false;
// One startup center sync per watch app launch; reconnects keep the receiver's calibration.
var centerOnFirstAccel = true;

function loadSettings() {
  var port = parseInt(localStorage.getItem("port"), 10);
  return {
    host: localStorage.getItem("host") || "",
    port: port > 0 ? port : DEFAULT_PORT,
    token: localStorage.getItem("token") || ""
  };
}

function escapeHtml(value) {
  return String(value)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

function buildConfigurationPage(settings) {
  var html = [
    "<!DOCTYPE html>",
    "<html>",
    "<head>",
    '<meta charset="utf-8">',
    '<meta name="viewport" content="width=device-width, initial-scale=1">',
    "<title>Settings</title>",
    "<style>",
    "body { font-family: sans-serif; margin: 16px; color: #111; background: #fff; }",
    "h1 { font-size: 20px; font-weight: 600; margin: 0 0 16px; }",
    "label { display: block; margin-top: 16px; font-size: 14px; }",
    "input { box-sizing: border-box; width: 100%; margin-top: 4px; padding: 10px; font-size: 16px; border: 1px solid #888; border-radius: 4px; }",
    "button { width: 100%; margin-top: 24px; padding: 12px; font-size: 16px; color: #fff; background: #111; border: 0; border-radius: 4px; }",
    "</style>",
    "</head>",
    "<body>",
    "<h1>Settings</h1>",
    '<form id="settings">',
    '<label for="host">Host</label>',
    '<input id="host" type="text" value="' + escapeHtml(settings.host) + '" autocapitalize="off" autocomplete="off" autocorrect="off" required>',
    '<label for="port">Port</label>',
    '<input id="port" type="number" value="' + escapeHtml(settings.port) + '">',
    '<label for="token">Token</label>',
    '<input id="token" type="text" value="' + escapeHtml(settings.token) + '" autocapitalize="off" autocomplete="off" autocorrect="off" required>',
    '<button type="submit">Save</button>',
    "</form>",
    "<script>",
    'document.getElementById("settings").addEventListener("submit", function(event) {',
    "  event.preventDefault();",
    '  var host = document.getElementById("host").value.trim();',
    '  var token = document.getElementById("token").value.trim();',
    '  if (host === "" || token === "") {',
    "    return;",
    "  }",
    '  var port = parseInt(document.getElementById("port").value, 10) || ' + DEFAULT_PORT + ";",
    "  var values = {host: host, port: port, token: token};",
    "  var encoded = encodeURIComponent(JSON.stringify(values));",
    '  var returnTo = window.location.search.match(/[?&]return_to=([^&]*)/);',
    "  // The emulator passes return_to; the phone intercepts the pebblejs://close scheme.",
    '  window.location.href = returnTo ? decodeURIComponent(returnTo[1]) + encoded : "pebblejs://close#" + encoded;',
    "});",
    "</script>",
    "</body>",
    "</html>"
  ];
  return html.join("\n");
}

function hasActiveSocket() {
  return socket !== null &&
    (socket.readyState === WebSocket.CONNECTING || socket.readyState === WebSocket.OPEN);
}

function relayConnected() {
  return socket !== null && socket.readyState === WebSocket.OPEN;
}

function scheduleReconnect() {
  if (idle || reconnectTimer !== null) {
    return;
  }
  var delay = reconnectDelayMs;
  reconnectDelayMs = Math.min(reconnectDelayMs * 2, MAX_RECONNECT_DELAY_MS);
  reconnectTimer = setTimeout(function() {
    reconnectTimer = null;
    connect();
  }, delay);
}

function connect() {
  if (idle || hasActiveSocket()) {
    return;
  }
  var settings = loadSettings();
  if (settings.host === "" || settings.token === "") {
    if (!warnedUnconfigured) {
      console.log("Host and token are not set; open settings to configure");
      warnedUnconfigured = true;
    }
    return;
  }
  warnedUnconfigured = false;
  var newSocket = new WebSocket(
    "ws://" + settings.host + ":" + settings.port + "/?token=" + encodeURIComponent(settings.token)
  );
  socket = newSocket;
  newSocket.onopen = function() {
    if (socket !== newSocket) {
      return;
    }
    reconnectDelayMs = RECONNECT_DELAY_MS;
    console.log("WS open " + settings.host + ":" + settings.port);
    publishRelayStatus();
  };
  newSocket.onclose = function(event) {
    if (socket !== newSocket) {
      return;
    }
    console.log("WS close " + event.code);
    socket = null;
    publishRelayStatus();
    scheduleReconnect();
  };
}

function cancelReconnect() {
  if (reconnectTimer !== null) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
  }
}

// A connected watch sends accel at about 20 Hz, so silence means the watch is offline or its
// outbox is stalled. Closing the socket makes the receiver release held buttons and unfreeze,
// which the stalled watch cannot ask for itself. Staying idle until the watch speaks again
// avoids reconnecting to the desktop for a watch that is not sending.
function enterIdle() {
  if (idle) {
    return;
  }
  idle = true;
  cancelReconnect();
  if (socket !== null) {
    var oldSocket = socket;
    socket = null;
    oldSocket.close();
  }
  publishRelayStatus();
}

function scheduleIdleCheck() {
  if (idle || idleTimer !== null) {
    return;
  }
  var delay = IDLE_TIMEOUT_MS - (Date.now() - lastWatchMessageAt);
  if (delay < 0) {
    delay = 0;
  }
  idleTimer = setTimeout(function() {
    idleTimer = null;
    if (idle) {
      return;
    }
    if (Date.now() - lastWatchMessageAt < IDLE_TIMEOUT_MS) {
      scheduleIdleCheck();
      return;
    }
    enterIdle();
  }, delay);
}

function noteWatchMessage() {
  lastWatchMessageAt = Date.now();
  var wasIdle = idle;
  if (idle) {
    idle = false;
    connect();
  }
  scheduleIdleCheck();
  return wasIdle;
}

function reconnect() {
  cancelReconnect();
  idle = false;
  reconnectDelayMs = RECONNECT_DELAY_MS;
  if (socket !== null) {
    var oldSocket = socket;
    socket = null;
    oldSocket.close();
  }
  lastWatchMessageAt = Date.now();
  publishRelayStatus();
  scheduleIdleCheck();
  connect();
}

function sendRelayStatus() {
  if (statusInFlight) {
    return;
  }
  var connected = relayConnected();
  statusInFlight = true;
  Pebble.sendAppMessage(
    {TYPE: "status", CONNECTED: connected ? 1 : 0},
    function() {
      statusInFlight = false;
      statusAttempts = 0;
      if (connected !== relayConnected()) {
        sendRelayStatus();
      }
    },
    function() {
      statusInFlight = false;
      if (connected !== relayConnected()) {
        statusAttempts = 0;
        sendRelayStatus();
      } else if (++statusAttempts < STATUS_MAX_ATTEMPTS) {
        statusRetryTimer = setTimeout(function() {
          statusRetryTimer = null;
          sendRelayStatus();
        }, STATUS_RETRY_DELAY_MS);
      }
    }
  );
}

function publishRelayStatus() {
  statusAttempts = 0;
  if (statusRetryTimer !== null) {
    clearTimeout(statusRetryTimer);
    statusRetryTimer = null;
  }
  sendRelayStatus();
}

function sendMessage(message) {
  if (socket === null || socket.readyState !== WebSocket.OPEN) {
    return false;
  }
  socket.send(JSON.stringify(message));
  return true;
}

Pebble.addEventListener("ready", function() {
  lastWatchMessageAt = Date.now();
  scheduleIdleCheck();
  connect();
});

Pebble.addEventListener("showConfiguration", function() {
  var page = buildConfigurationPage(loadSettings());
  Pebble.openURL("data:text/html;charset=utf-8," + encodeURIComponent(page));
});

Pebble.addEventListener("webviewclosed", function(event) {
  if (!event.response) {
    return;
  }
  var values = JSON.parse(decodeURIComponent(event.response));
  var host = String(values.host || "").trim();
  var token = String(values.token || "").trim();
  if (host === "" || token === "") {
    return;
  }
  var port = parseInt(values.port, 10) || DEFAULT_PORT;
  localStorage.setItem("host", host);
  localStorage.setItem("port", String(port));
  localStorage.setItem("token", token);
  reconnect();
});

Pebble.addEventListener("appmessage", function(event) {
  var wasIdle = noteWatchMessage();
  var payload = event.payload;
  switch (payload.TYPE) {
    case "accel":
      if (sendMessage({type: "accel", x: payload.X, y: payload.Y, z: payload.Z}) &&
          centerOnFirstAccel &&
          Math.sqrt(payload.X * payload.X + payload.Y * payload.Y +
                    payload.Z * payload.Z) >= MIN_ACCEL_LENGTH) {
        centerOnFirstAccel = false;
        sendMessage({type: "center"});
      }
      break;
    case "center":
    case "freeze":
      sendMessage({type: payload.TYPE});
      break;
    case "down":
    case "up":
      sendMessage({type: payload.TYPE, button: payload.BUTTON});
      break;
    case "hello":
      if (!wasIdle && socket === null && reconnectTimer === null) {
        connect();
      }
      publishRelayStatus();
      break;
  }
});
