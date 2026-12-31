// SPDX-License-Identifier: AGPL-3.0-or-later
#include <math.h>
#include <pebble.h>
#include <string.h>
#include "message_keys.auto.h"

#define TOUCH_HOLD_MS 250
#define TOUCH_MOVE_THRESHOLD_PX 25
#define TOUCH_GESTURE_CONTROL_SLOTS 3
#define ACCEL_SAMPLES_PER_UPDATE 5
#define CONTROL_QUEUE_CAPACITY 64

#define DISPLAY_TILT_RANGE_DEGREES 15.0f
#define DISPLAY_SWAP_AXES false
#define DISPLAY_INVERT_X false
#define DISPLAY_INVERT_Y true
#define DISPLAY_MIN_ACCEL_LENGTH 100.0f
#define DISPLAY_CROSSHAIR_RADIUS 62
#define DISPLAY_CROSSHAIR_CENTER_Y_OFFSET 4
#define DISPLAY_BALL_RADIUS 8
// Leave 1 px for rounding so the full ball stays inside the crosshair.
#define DISPLAY_MAX_BALL_DISTANCE (DISPLAY_CROSSHAIR_RADIUS - DISPLAY_BALL_RADIUS - 1)
#define DISPLAY_HEADER_ICON_SIZE 18
#define DISPLAY_PI 3.14159265358979323846f
#define ROTATION_STEPS 4
#define PERSIST_KEY_ROTATION 1
#define STUCK_SEND_MS 2000
#define PROBE_INITIAL_MS 1000
#define PROBE_MAX_MS 10000

static const char *const s_rotation_labels[ROTATION_STEPS] = {
  "Rotation: 0°",
  "Rotation: 90°",
  "Rotation: 180°",
  "Rotation: 270°",
};

typedef enum {
  ControlTypeCenter,
  ControlTypeFreeze,
  ControlTypeDown,
  ControlTypeUp,
  ControlTypeAccel,
} ControlType;

typedef enum {
  ButtonLeft,
  ButtonRight,
} SideButton;

typedef struct {
  ControlType type;
  SideButton button;
  int32_t x;
  int32_t y;
  int32_t z;
} ControlMessage;

typedef enum {
  TouchStateIdle,
  TouchStateFrozen,
  TouchStateLeftDown,
  TouchStateRightDown,
} TouchState;

typedef enum {
  PressIndicatorNone,
  PressIndicatorLeft,
  PressIndicatorRight,
} PressIndicator;

typedef enum {
  LinkDownReasonStart,
  LinkDownReasonDesktop,
  LinkDownReasonPhone,
  LinkDownReasonSend,
  LinkDownReasonStuck,
} LinkDownReason;

typedef struct {
  float x;
  float y;
  float z;
} GravityVector;

static Window *s_window;
static Layer *s_display_layer;
static GBitmap *s_header_icon;

static GPoint s_ball_offset;
static PressIndicator s_press_indicator;
static bool s_center_gravity_set;
static bool s_latest_gravity_set;
static GravityVector s_center_gravity;
static GravityVector s_latest_gravity;
static GravityVector s_side_axis;
static GravityVector s_vertical_axis;
static int32_t s_latest_raw_x;
static int32_t s_latest_raw_y;
static int32_t s_latest_raw_z;
static uint8_t s_rotation_steps;

static ControlMessage s_control_queue[CONTROL_QUEUE_CAPACITY];
static uint8_t s_control_head;
static uint8_t s_control_count;
static bool s_control_in_flight;
static uint8_t s_gesture_reserved_slots;

static TouchState s_touch_state;
static int16_t s_touch_start_x;
static int16_t s_touch_start_y;
static int16_t s_touch_last_x;
static int16_t s_touch_last_y;
static AppTimer *s_touch_timer;
static bool s_link_up;
static LinkDownReason s_link_down_reason;
static bool s_js_connected;
static uint32_t s_probe_delay_ms;
static AppTimer *s_probe_timer;
static bool s_outbox_in_flight;
static bool s_outbox_is_probe;
static bool s_outbox_needs_probe;
static uint32_t s_outbox_started_ms;

static const char *prv_control_type_name(ControlType type) {
  switch (type) {
    case ControlTypeCenter:
      return "center";
    case ControlTypeFreeze:
      return "freeze";
    case ControlTypeDown:
      return "down";
    case ControlTypeUp:
      return "up";
    case ControlTypeAccel:
      return "accel";
  }
  return "";
}

static void prv_flush_control_queue(void);
static void prv_send_accel(int32_t x, int32_t y, int32_t z);
static void prv_refresh_display(void);
static void prv_set_link_down(LinkDownReason reason);
static void prv_try_set_link_up(void);
static void prv_reset_touch_state(void);
static void prv_cancel_touch_timer(void);

static uint32_t prv_now_ms(void) {
  // time_ms returns only the millisecond part; combine it with seconds across boundaries.
  time_t seconds = 0;
  uint16_t milliseconds = 0;
  time_ms(&seconds, &milliseconds);
  return (uint32_t)seconds * 1000u + milliseconds;
}

static void prv_mark_link_failed(LinkDownReason reason) {
  s_js_connected = false;
  s_outbox_needs_probe = true;
  s_outbox_is_probe = false;
  prv_set_link_down(reason);
}

static void prv_handle_send_failure(AppMessageResult result) {
  if (result == APP_MSG_BUSY && s_outbox_in_flight) {
    return;
  }
  prv_mark_link_failed(result == APP_MSG_BUSY ? LinkDownReasonStuck : LinkDownReasonSend);
}

static void prv_probe_timer_callback(void *context);

static void prv_schedule_probe(void) {
  if (s_link_up || s_probe_timer != NULL) {
    return;
  }
  s_probe_timer = app_timer_register(s_probe_delay_ms, prv_probe_timer_callback, NULL);
  s_probe_delay_ms *= 2;
  if (s_probe_delay_ms > PROBE_MAX_MS) {
    s_probe_delay_ms = PROBE_MAX_MS;
  }
}

static void prv_set_link_down(LinkDownReason reason) {
  static const char *const reason_names[] = {
    "start", "desktop", "phone", "send", "stuck",
  };
  if (!s_link_up) {
    if ((reason == LinkDownReasonDesktop || reason == LinkDownReasonPhone) &&
        s_link_down_reason != reason) {
      s_link_down_reason = reason;
      prv_refresh_display();
    }
    return;
  }
  s_link_up = false;
  s_link_down_reason = reason;
  s_js_connected = false;
  s_control_in_flight = false;
  APP_LOG(APP_LOG_LEVEL_INFO, "Link down %s", reason_names[reason]);
  app_comm_set_sniff_interval(SNIFF_INTERVAL_NORMAL);
  s_probe_delay_ms = PROBE_INITIAL_MS;
  prv_schedule_probe();
  prv_refresh_display();
}

static void prv_try_set_link_up(void) {
  if (s_link_up || !s_js_connected || s_outbox_needs_probe ||
      !connection_service_peek_pebble_app_connection() ||
      !connection_service_peek_pebblekit_connection()) {
    return;
  }
  s_link_up = true;
  APP_LOG(APP_LOG_LEVEL_INFO, "Link up");
  if (s_probe_timer != NULL) {
    app_timer_cancel(s_probe_timer);
    s_probe_timer = NULL;
  }
  s_probe_delay_ms = PROBE_INITIAL_MS;
  app_comm_set_sniff_interval(SNIFF_INTERVAL_REDUCED);
  s_control_head = 0;
  s_control_count = 0;
  s_control_in_flight = false;
  prv_reset_touch_state();
  prv_refresh_display();
}

// On a Round 2 with Android, unlocking the phone was seen to stall one AppMessage for over a
// minute with neither the sent nor the failed callback, while every later begin returned
// APP_MSG_BUSY. PebbleOS keeps the outbox busy after its ack timeout until the transport
// consumes the data, so callbacks cannot detect this. App timers and Back also stopped while
// accel callbacks kept running, which is why the accel handler drives this check too.
static void prv_check_stuck_send(uint32_t now) {
  if (!s_outbox_in_flight) {
    return;
  }
  int32_t elapsed = (int32_t)(now - s_outbox_started_ms);
  if (elapsed >= 0 && elapsed <= STUCK_SEND_MS) {
    return;
  }
  s_outbox_in_flight = false;
  s_control_in_flight = false;
  prv_mark_link_failed(LinkDownReasonStuck);
}

static void prv_probe_timer_callback(void *context) {
  s_probe_timer = NULL;
  if (s_link_up) {
    return;
  }
  prv_check_stuck_send(prv_now_ms());
  DictionaryIterator *iter;
  AppMessageResult begin_result = app_message_outbox_begin(&iter);
  if (begin_result != APP_MSG_OK) {
    prv_handle_send_failure(begin_result);
  } else {
    dict_write_cstring(iter, MESSAGE_KEY_TYPE, "hello");
    AppMessageResult send_result = app_message_outbox_send();
    if (send_result != APP_MSG_OK) {
      prv_handle_send_failure(send_result);
    } else {
      s_outbox_in_flight = true;
      s_outbox_is_probe = true;
      s_outbox_started_ms = prv_now_ms();
    }
  }
  prv_schedule_probe();
}

static void prv_connection_handler(bool connected) {
  if (!connected) {
    prv_set_link_down(LinkDownReasonPhone);
  }
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *type_tuple = dict_find(iter, MESSAGE_KEY_TYPE);
  if (type_tuple == NULL || strcmp(type_tuple->value->cstring, "status") != 0) {
    return;
  }
  Tuple *connected_tuple = dict_find(iter, MESSAGE_KEY_CONNECTED);
  if (connected_tuple == NULL) {
    return;
  }
  if (connected_tuple->value->int32 != 0) {
    s_js_connected = true;
    prv_try_set_link_up();
  } else {
    s_js_connected = false;
    prv_set_link_down(LinkDownReasonDesktop);
  }
}

static bool prv_has_control_slots(uint8_t needed) {
  return CONTROL_QUEUE_CAPACITY - s_control_count >= s_gesture_reserved_slots + needed;
}

static void prv_push_control(ControlType type, SideButton button) {
  uint8_t tail = (s_control_head + s_control_count) % CONTROL_QUEUE_CAPACITY;
  s_control_queue[tail].type = type;
  s_control_queue[tail].button = button;
  s_control_queue[tail].x = 0;
  s_control_queue[tail].y = 0;
  s_control_queue[tail].z = 0;
  s_control_count++;
  prv_flush_control_queue();
}

static void prv_push_accel_control(int32_t x, int32_t y, int32_t z) {
  uint8_t tail = (s_control_head + s_control_count) % CONTROL_QUEUE_CAPACITY;
  s_control_queue[tail].type = ControlTypeAccel;
  s_control_queue[tail].button = ButtonLeft;
  s_control_queue[tail].x = x;
  s_control_queue[tail].y = y;
  s_control_queue[tail].z = z;
  s_control_count++;
  prv_flush_control_queue();
}

static void prv_enqueue_control(ControlType type, SideButton button) {
  if (!s_link_up) {
    return;
  }
  if (!prv_has_control_slots(1)) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Control queue full, dropping %s", prv_control_type_name(type));
    return;
  }
  prv_push_control(type, button);
}

static void prv_enqueue_gesture_control(ControlType type, SideButton button) {
  if (!s_link_up) {
    return;
  }
  if (s_gesture_reserved_slots == 0) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Missing gesture reservation, dropping %s",
            prv_control_type_name(type));
    return;
  }
  s_gesture_reserved_slots--;
  prv_push_control(type, button);
}

static void prv_write_control(DictionaryIterator *iter, const ControlMessage *message) {
  if (message->type == ControlTypeAccel) {
    dict_write_cstring(iter, MESSAGE_KEY_TYPE, "accel");
    dict_write_int32(iter, MESSAGE_KEY_X, message->x);
    dict_write_int32(iter, MESSAGE_KEY_Y, message->y);
    dict_write_int32(iter, MESSAGE_KEY_Z, message->z);
    return;
  }
  dict_write_cstring(iter, MESSAGE_KEY_TYPE, prv_control_type_name(message->type));
  if (message->type == ControlTypeDown || message->type == ControlTypeUp) {
    dict_write_cstring(iter, MESSAGE_KEY_BUTTON,
                       message->button == ButtonLeft ? "left" : "right");
  }
}

static void prv_flush_control_queue(void) {
  if (!s_link_up || s_control_count == 0 || s_control_in_flight || s_outbox_in_flight) {
    return;
  }
  DictionaryIterator *iter;
  AppMessageResult begin_result = app_message_outbox_begin(&iter);
  if (begin_result != APP_MSG_OK) {
    prv_handle_send_failure(begin_result);
    return;
  }
  const ControlMessage *message = &s_control_queue[s_control_head];
  prv_write_control(iter, message);
  AppMessageResult send_result = app_message_outbox_send();
  if (send_result != APP_MSG_OK) {
    prv_handle_send_failure(send_result);
    return;
  }
  s_control_in_flight = true;
  s_outbox_in_flight = true;
  s_outbox_is_probe = false;
  s_outbox_started_ms = prv_now_ms();
}

static void prv_outbox_sent(DictionaryIterator *iter, void *context) {
  bool was_probe = s_outbox_is_probe;
  s_outbox_in_flight = false;
  s_outbox_is_probe = false;
  if (was_probe) {
    s_outbox_needs_probe = false;
    prv_try_set_link_up();
  }
  if (!s_link_up) {
    return;
  }
  if (s_control_in_flight) {
    s_control_head = (s_control_head + 1) % CONTROL_QUEUE_CAPACITY;
    s_control_count--;
    s_control_in_flight = false;
  }
  prv_flush_control_queue();
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  s_outbox_in_flight = false;
  s_control_in_flight = false;
  prv_mark_link_failed(LinkDownReasonSend);
}

static void prv_refresh_display(void) {
  if (s_display_layer != NULL) {
    layer_mark_dirty(s_display_layer);
  }
}

static void prv_set_ball_offset(int32_t x, int32_t y) {
  GPoint offset = GPoint(x, y);
  if (gpoint_equal(&offset, &s_ball_offset)) {
    return;
  }
  s_ball_offset = offset;
  prv_refresh_display();
}

static void prv_set_press_indicator(PressIndicator indicator) {
  if (s_press_indicator == indicator) {
    return;
  }
  s_press_indicator = indicator;
  prv_refresh_display();
}

static float prv_clamp_unit(float value) {
  if (value < -1.0f) {
    return -1.0f;
  }
  if (value > 1.0f) {
    return 1.0f;
  }
  return value;
}

static float prv_dot(GravityVector first, GravityVector second) {
  return first.x * second.x + first.y * second.y + first.z * second.z;
}

static GravityVector prv_cross(GravityVector first, GravityVector second) {
  return (GravityVector) {
    first.y * second.z - first.z * second.y,
    first.z * second.x - first.x * second.z,
    first.x * second.y - first.y * second.x,
  };
}

static GravityVector prv_rotate(GravityVector vector, GravityVector axis, float angle) {
  float cos_angle = cosf(angle);
  float sin_angle = sinf(angle);
  float axis_projection = prv_dot(axis, vector) * (1.0f - cos_angle);
  GravityVector rotated_axis = prv_cross(axis, vector);
  return (GravityVector) {
    vector.x * cos_angle + rotated_axis.x * sin_angle + axis.x * axis_projection,
    vector.y * cos_angle + rotated_axis.y * sin_angle + axis.y * axis_projection,
    vector.z * cos_angle + rotated_axis.z * sin_angle + axis.z * axis_projection,
  };
}

static void prv_set_center_gravity(GravityVector gravity) {
  // Mirrors desktop/pebble-cursor.py's gravity frame so the ball moves in the same
  // direction as the desktop cursor target.
  s_center_gravity = gravity;
  GravityVector up_gravity = { 0.0f, 0.0f, -1.0f };
  GravityVector axis = prv_cross(up_gravity, gravity);
  float axis_length = sqrtf(prv_dot(axis, axis));
  if (axis_length < 1e-6f) {
    axis = (GravityVector) { 1.0f, 0.0f, 0.0f };
  } else {
    axis = (GravityVector) { axis.x / axis_length, axis.y / axis_length,
                             axis.z / axis_length };
  }
  float angle = acosf(prv_clamp_unit(prv_dot(up_gravity, gravity)));
  GravityVector x_axis = { 1.0f, 0.0f, 0.0f };
  GravityVector y_axis = { 0.0f, 1.0f, 0.0f };
  s_side_axis = prv_rotate(x_axis, axis, angle);
  s_vertical_axis = prv_rotate(y_axis, axis, angle);
  s_center_gravity_set = true;
}

static float prv_tilt_offset_degrees(GravityVector gravity, GravityVector axis) {
  return asinf(prv_clamp_unit(prv_dot(gravity, axis))) * 180.0f / DISPLAY_PI;
}

static GravityVector prv_rotate_gravity(GravityVector physical_gravity) {
  if (s_rotation_steps == 0) {
    return physical_gravity;
  }
  float angle = (float)s_rotation_steps * (DISPLAY_PI / 2.0f);
  return prv_rotate(physical_gravity, s_center_gravity, angle);
}

static void prv_update_ball_from_orientation(GravityVector orientation) {
  float roll_offset = prv_tilt_offset_degrees(orientation, s_side_axis);
  float pitch_offset = prv_tilt_offset_degrees(orientation, s_vertical_axis);
  if (DISPLAY_SWAP_AXES) {
    float temporary = roll_offset;
    roll_offset = pitch_offset;
    pitch_offset = temporary;
  }
  if (DISPLAY_INVERT_X) {
    roll_offset = -roll_offset;
  }
  if (DISPLAY_INVERT_Y) {
    pitch_offset = -pitch_offset;
  }

  float normalized_x = roll_offset / DISPLAY_TILT_RANGE_DEGREES;
  float normalized_y = pitch_offset / DISPLAY_TILT_RANGE_DEGREES;
  float distance = sqrtf(normalized_x * normalized_x + normalized_y * normalized_y);
  if (distance > 1.0f) {
    normalized_x /= distance;
    normalized_y /= distance;
  }
  int32_t ball_x = (int32_t)lroundf(normalized_x * DISPLAY_MAX_BALL_DISTANCE);
  int32_t ball_y = (int32_t)lroundf(normalized_y * DISPLAY_MAX_BALL_DISTANCE);
  prv_set_ball_offset(ball_x, ball_y);
}

static void prv_update_ball_from_latest_gravity(void) {
  if (!s_center_gravity_set || !s_latest_gravity_set) {
    return;
  }
  prv_update_ball_from_orientation(prv_rotate_gravity(s_latest_gravity));
}

static void prv_process_accel_sample(int32_t raw_x, int32_t raw_y, int32_t raw_z) {
  GravityVector raw = { (float)raw_x, (float)raw_y, (float)raw_z };
  float length = sqrtf(prv_dot(raw, raw));
  if (length < DISPLAY_MIN_ACCEL_LENGTH) {
    prv_send_accel(raw_x, raw_y, raw_z);
    return;
  }
  GravityVector gravity = { raw.x / length, raw.y / length, raw.z / length };
  s_latest_gravity = gravity;
  s_latest_gravity_set = true;
  s_latest_raw_x = raw_x;
  s_latest_raw_y = raw_y;
  s_latest_raw_z = raw_z;

  bool just_centered = !s_center_gravity_set;
  if (just_centered) {
    prv_set_center_gravity(gravity);
  }
  GravityVector orientation = just_centered ? gravity : prv_rotate_gravity(gravity);
  if (just_centered || s_rotation_steps == 0) {
    prv_send_accel(raw_x, raw_y, raw_z);
  } else {
    prv_send_accel((int32_t)lroundf(orientation.x * length),
                   (int32_t)lroundf(orientation.y * length),
                   (int32_t)lroundf(orientation.z * length));
  }
  prv_update_ball_from_orientation(orientation);
}

static GColor prv_ball_color(void) {
  switch (s_press_indicator) {
    case PressIndicatorLeft:
      return GColorBrightGreen;
    case PressIndicatorRight:
      return GColorOrange;
    case PressIndicatorNone:
      break;
  }
  return GColorVividCerulean;
}

static void prv_display_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  graphics_context_set_antialiased(ctx, true);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);

  GPoint crosshair_center = GPoint(bounds.size.w / 2,
                                   bounds.size.h / 2 - DISPLAY_CROSSHAIR_CENTER_Y_OFFSET);
  graphics_context_set_stroke_color(ctx, GColorDarkGray);
  graphics_context_set_stroke_width(ctx, 1);
  graphics_draw_circle(ctx, crosshair_center, DISPLAY_CROSSHAIR_RADIUS);
  graphics_draw_line(ctx,
                     GPoint(crosshair_center.x - DISPLAY_CROSSHAIR_RADIUS, crosshair_center.y),
                     GPoint(crosshair_center.x + DISPLAY_CROSSHAIR_RADIUS, crosshair_center.y));
  graphics_draw_line(ctx,
                     GPoint(crosshair_center.x, crosshair_center.y - DISPLAY_CROSSHAIR_RADIUS),
                     GPoint(crosshair_center.x, crosshair_center.y + DISPLAY_CROSSHAIR_RADIUS));

  graphics_context_set_fill_color(ctx, prv_ball_color());
  graphics_fill_circle(ctx,
                       GPoint(crosshair_center.x + s_ball_offset.x,
                              crosshair_center.y + s_ball_offset.y),
                       DISPLAY_BALL_RADIUS);

  GFont title_font = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  const char *title = "Tilt Cursor";
  GSize title_size = graphics_text_layout_get_content_size(
      title, title_font, GRect(0, 0, bounds.size.w, 30), GTextOverflowModeTrailingEllipsis,
      GTextAlignmentLeft);
  int16_t header_gap = 6;
  int16_t header_width = DISPLAY_HEADER_ICON_SIZE + header_gap + title_size.w;
  int16_t header_x = (bounds.size.w - header_width) / 2;
  int16_t header_center_y = 34;
  graphics_context_set_compositing_mode(ctx, GCompOpSet);
  graphics_draw_bitmap_in_rect(
      ctx, s_header_icon,
      GRect(header_x, header_center_y - DISPLAY_HEADER_ICON_SIZE / 2,
            DISPLAY_HEADER_ICON_SIZE, DISPLAY_HEADER_ICON_SIZE));
  graphics_context_set_compositing_mode(ctx, GCompOpAssign);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, title, title_font,
                     GRect(header_x + DISPLAY_HEADER_ICON_SIZE + header_gap,
                           header_center_y - title_size.h / 2, title_size.w, title_size.h),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);

  GFont guide_font = fonts_get_system_font(FONT_KEY_GOTHIC_14);
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, s_rotation_labels[s_rotation_steps], guide_font,
                     GRect(0, 48, bounds.size.w, 18), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);
  if (!s_link_up) {
    graphics_context_set_text_color(ctx, GColorOrange);
    const char *status = s_link_down_reason == LinkDownReasonPhone
                             ? "Phone offline"
                             : "Desktop offline";
    graphics_draw_text(ctx, status, guide_font,
                       GRect(0, 194, bounds.size.w, 18), GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);
    return;
  }
  graphics_draw_text(ctx, "Tap: left click  Swipe: right click", guide_font,
                     GRect(0, 194, bounds.size.w, 18), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);
  graphics_draw_text(ctx, "Hold: drag  Select: center", guide_font,
                     GRect(0, 212, bounds.size.w, 18), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);
}

static void prv_send_accel(int32_t x, int32_t y, int32_t z) {
  if (!s_link_up) {
    return;
  }
  if (s_control_count > 0) {
    // Retry a stalled control send; accel never jumps ahead of pending controls.
    prv_flush_control_queue();
    return;
  }
  if (s_outbox_in_flight) {
    return;
  }
  DictionaryIterator *iter;
  AppMessageResult begin_result = app_message_outbox_begin(&iter);
  if (begin_result != APP_MSG_OK) {
    prv_handle_send_failure(begin_result);
    return;
  }
  dict_write_cstring(iter, MESSAGE_KEY_TYPE, "accel");
  dict_write_int32(iter, MESSAGE_KEY_X, x);
  dict_write_int32(iter, MESSAGE_KEY_Y, y);
  dict_write_int32(iter, MESSAGE_KEY_Z, z);
  AppMessageResult send_result = app_message_outbox_send();
  if (send_result != APP_MSG_OK) {
    prv_handle_send_failure(send_result);
    return;
  }
  s_outbox_in_flight = true;
  s_outbox_is_probe = false;
  s_outbox_started_ms = prv_now_ms();
}

static void prv_accel_handler(AccelData *data, uint32_t num_samples) {
  if (num_samples == 0) {
    return;
  }
  int32_t sum_x = 0;
  int32_t sum_y = 0;
  int32_t sum_z = 0;
  for (uint32_t i = 0; i < num_samples; i++) {
    sum_x += data[i].x;
    sum_y += data[i].y;
    sum_z += data[i].z;
  }
  int32_t average_x = sum_x / (int32_t)num_samples;
  int32_t average_y = sum_y / (int32_t)num_samples;
  int32_t average_z = sum_z / (int32_t)num_samples;
  prv_check_stuck_send(prv_now_ms());
  prv_process_accel_sample(average_x, average_y, average_z);
}

static void prv_cancel_touch_timer(void) {
  if (s_touch_timer != NULL) {
    app_timer_cancel(s_touch_timer);
    s_touch_timer = NULL;
  }
}

static bool prv_touch_position_is_valid(int16_t x, int16_t y) {
  return x != 0 || y != 0;
}

static bool prv_touch_moved_far_enough(int16_t x, int16_t y) {
  int32_t delta_x = x - s_touch_start_x;
  int32_t delta_y = y - s_touch_start_y;
  return delta_x * delta_x + delta_y * delta_y >
         TOUCH_MOVE_THRESHOLD_PX * TOUCH_MOVE_THRESHOLD_PX;
}

static bool prv_touch_liftoff_moved_far_enough(const TouchEvent *event) {
  int16_t x = event->x;
  int16_t y = event->y;
  if (!prv_touch_position_is_valid(x, y)) {
    // (0, 0) is outside the round display's touchable area; the Round 2 touch
    // driver reports it as a synthetic liftoff after a read failure.
    x = s_touch_last_x;
    y = s_touch_last_y;
  }
  return prv_touch_moved_far_enough(x, y);
}

static void prv_touch_timer_callback(void *context) {
  s_touch_timer = NULL;
  if (s_touch_state != TouchStateFrozen) {
    return;
  }
  s_touch_state = TouchStateLeftDown;
  prv_enqueue_gesture_control(ControlTypeDown, ButtonLeft);
  prv_set_press_indicator(PressIndicatorLeft);
}

static void prv_reset_touch_state(void) {
  prv_cancel_touch_timer();
  s_touch_state = TouchStateIdle;
  s_gesture_reserved_slots = 0;
  prv_set_press_indicator(PressIndicatorNone);
}

static void prv_touch_handler(const TouchEvent *event, void *context) {
  switch (event->type) {
    case TouchEvent_Touchdown:
      if (s_touch_state != TouchStateIdle) {
        break;
      }
      if (s_link_up && CONTROL_QUEUE_CAPACITY - s_control_count < TOUCH_GESTURE_CONTROL_SLOTS) {
        APP_LOG(APP_LOG_LEVEL_ERROR, "Control queue full, ignoring touch gesture");
        break;
      }
      s_touch_state = TouchStateFrozen;
      s_touch_start_x = event->x;
      s_touch_start_y = event->y;
      s_touch_last_x = event->x;
      s_touch_last_y = event->y;
      if (s_link_up) {
        s_gesture_reserved_slots = TOUCH_GESTURE_CONTROL_SLOTS;
        prv_enqueue_gesture_control(ControlTypeFreeze, ButtonLeft);
      }
      prv_cancel_touch_timer();
      s_touch_timer = app_timer_register(TOUCH_HOLD_MS, prv_touch_timer_callback, NULL);
      break;
    case TouchEvent_PositionUpdate:
      if (!prv_touch_position_is_valid(event->x, event->y)) {
        break;
      }
      s_touch_last_x = event->x;
      s_touch_last_y = event->y;
      if (s_touch_state != TouchStateFrozen) {
        break;
      }
      if (prv_touch_moved_far_enough(event->x, event->y)) {
        prv_cancel_touch_timer();
        s_touch_state = TouchStateRightDown;
        prv_enqueue_gesture_control(ControlTypeDown, ButtonRight);
        prv_set_press_indicator(PressIndicatorRight);
      }
      break;
    case TouchEvent_Liftoff:
      switch (s_touch_state) {
        case TouchStateFrozen:
          prv_cancel_touch_timer();
          s_touch_state = TouchStateIdle;
          if (prv_touch_liftoff_moved_far_enough(event)) {
            prv_enqueue_gesture_control(ControlTypeDown, ButtonRight);
            prv_enqueue_gesture_control(ControlTypeUp, ButtonRight);
          } else {
            prv_enqueue_gesture_control(ControlTypeDown, ButtonLeft);
            prv_enqueue_gesture_control(ControlTypeUp, ButtonLeft);
          }
          break;
        case TouchStateLeftDown:
          s_touch_state = TouchStateIdle;
          prv_enqueue_gesture_control(ControlTypeUp, ButtonLeft);
          break;
        case TouchStateRightDown:
          s_touch_state = TouchStateIdle;
          prv_enqueue_gesture_control(ControlTypeUp, ButtonRight);
          break;
        case TouchStateIdle:
          break;
      }
      prv_set_press_indicator(PressIndicatorNone);
      break;
  }
}

static void prv_select_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (!s_latest_gravity_set) {
    prv_enqueue_control(ControlTypeCenter, ButtonLeft);
    return;
  }
  if (s_link_up && !prv_has_control_slots(2)) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Control queue full, dropping recenter");
    return;
  }
  prv_set_center_gravity(s_latest_gravity);
  prv_set_ball_offset(0, 0);
  if (!s_link_up) {
    return;
  }
  // The receiver centers on its last received accel sample, so send the physical
  // center orientation first and then the center message.
  prv_push_accel_control(s_latest_raw_x, s_latest_raw_y, s_latest_raw_z);
  prv_push_control(ControlTypeCenter, ButtonLeft);
}

static void prv_change_rotation(int8_t delta) {
  int32_t next = ((int32_t)s_rotation_steps + delta + ROTATION_STEPS) % ROTATION_STEPS;
  if (next < 0) {
    next += ROTATION_STEPS;
  }
  if ((uint8_t)next == s_rotation_steps) {
    return;
  }
  s_rotation_steps = (uint8_t)next;
  if (persist_write_int(PERSIST_KEY_ROTATION, (int32_t)s_rotation_steps) < 0) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "Failed to persist rotation");
  }
  prv_refresh_display();
  prv_update_ball_from_latest_gravity();
}

static void prv_up_click_handler(ClickRecognizerRef recognizer, void *context) {
  prv_change_rotation(1);
}

static void prv_down_click_handler(ClickRecognizerRef recognizer, void *context) {
  prv_change_rotation(-1);
}

static void prv_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_up_click_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_down_click_handler);
}

static void prv_window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);
  s_header_icon = gbitmap_create_with_resource(RESOURCE_ID_IMAGE_HEADER_ICON);
  s_display_layer = layer_create(bounds);
  layer_set_update_proc(s_display_layer, prv_display_update_proc);
  layer_add_child(window_layer, s_display_layer);
}

static void prv_window_unload(Window *window) {
  layer_destroy(s_display_layer);
  s_display_layer = NULL;
  gbitmap_destroy(s_header_icon);
  s_header_icon = NULL;
}

static void prv_init(void) {
  app_message_register_outbox_sent(prv_outbox_sent);
  app_message_register_outbox_failed(prv_outbox_failed);
  app_message_register_inbox_received(prv_inbox_received);
  app_message_open(256, 256);

  app_comm_set_sniff_interval(SNIFF_INTERVAL_NORMAL);
  s_link_down_reason = LinkDownReasonStart;
  s_probe_delay_ms = PROBE_INITIAL_MS;

  s_touch_state = TouchStateIdle;
  s_ball_offset = GPointZero;
  s_press_indicator = PressIndicatorNone;
  s_center_gravity_set = false;
  s_latest_gravity_set = false;
  s_latest_raw_x = 0;
  s_latest_raw_y = 0;
  s_latest_raw_z = 0;
  int32_t saved_rotation = persist_read_int(PERSIST_KEY_ROTATION);
  if (saved_rotation < 0 || saved_rotation >= ROTATION_STEPS) {
    saved_rotation = 0;
  }
  s_rotation_steps = (uint8_t)saved_rotation;

  s_window = window_create();
  window_set_background_color(s_window, GColorBlack);
  window_set_touch_bridge_disabled(s_window, true);
  window_set_click_config_provider(s_window, prv_click_config_provider);
  window_set_window_handlers(s_window, (WindowHandlers) {
    .load = prv_window_load,
    .unload = prv_window_unload,
  });
  window_stack_push(s_window, true);

  // Subscribe before setting the rate: the 4.44 gabbro firmware rejects the rate
  // change while nothing is subscribed and silently stays at 25 Hz.
  accel_data_service_subscribe(ACCEL_SAMPLES_PER_UPDATE, prv_accel_handler);
  int sampling_rate_result = accel_service_set_sampling_rate(ACCEL_SAMPLING_100HZ);
  if (sampling_rate_result != 0) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Failed to set accel sampling rate: %d", sampling_rate_result);
  }
  touch_service_subscribe(prv_touch_handler, NULL);
  connection_service_subscribe((ConnectionHandlers) {
    .pebble_app_connection_handler = prv_connection_handler,
    .pebblekit_connection_handler = prv_connection_handler,
  });
  prv_schedule_probe();
  APP_LOG(APP_LOG_LEVEL_INFO, "Link down start");
}

static void prv_deinit(void) {
  if (s_probe_timer != NULL) {
    app_timer_cancel(s_probe_timer);
    s_probe_timer = NULL;
  }
  prv_cancel_touch_timer();
  connection_service_unsubscribe();
  touch_service_unsubscribe();
  accel_data_service_unsubscribe();
  window_destroy(s_window);
  app_message_deregister_callbacks();
  app_comm_set_sniff_interval(SNIFF_INTERVAL_NORMAL);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
