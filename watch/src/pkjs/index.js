// SPDX-License-Identifier: AGPL-3.0-or-later
// HOST, PORT and TOKEN live in the gitignored config.js so the token never
// reaches git; copy config.example.js to config.js and fill it in.
var config = require("./config");
var HOST = config.HOST;
var PORT = config.PORT;
var TOKEN = config.TOKEN;
var RECONNECT_DELAY_MS = 1000;

var socket = null;
var reconnectTimer = null;

function scheduleReconnect() {
  if (reconnectTimer !== null) {
    return;
  }
  reconnectTimer = setTimeout(function() {
    reconnectTimer = null;
    connect();
  }, RECONNECT_DELAY_MS);
}

function connect() {
  socket = new WebSocket("ws://" + HOST + ":" + PORT + "/?token=" + encodeURIComponent(TOKEN));
  socket.onopen = function() {
    console.log("Connected to ws://" + HOST + ":" + PORT);
  };
  socket.onclose = function() {
    console.log("Disconnected from ws://" + HOST + ":" + PORT);
    socket = null;
    scheduleReconnect();
  };
}

function sendMessage(message) {
  if (socket === null || socket.readyState !== WebSocket.OPEN) {
    return;
  }
  socket.send(JSON.stringify(message));
}

Pebble.addEventListener("ready", function() {
  connect();
});

Pebble.addEventListener("appmessage", function(event) {
  var payload = event.payload;
  switch (payload.TYPE) {
    case "accel":
      sendMessage({type: "accel", x: payload.X, y: payload.Y, z: payload.Z});
      break;
    case "center":
    case "freeze":
      sendMessage({type: payload.TYPE});
      break;
    case "down":
    case "up":
      sendMessage({type: payload.TYPE, button: payload.BUTTON});
      break;
  }
});
