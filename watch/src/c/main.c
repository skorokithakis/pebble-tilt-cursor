// SPDX-License-Identifier: AGPL-3.0-or-later
#include <pebble.h>
#include "message_keys.auto.h"

#define TOUCH_HOLD_MS 250
#define TOUCH_MOVE_THRESHOLD_PX 25
#define TOUCH_GESTURE_CONTROL_SLOTS 3
#define ACCEL_SAMPLES_PER_UPDATE 5
#define CONTROL_QUEUE_CAPACITY 64

typedef enum {
  ControlTypeCenter,
  ControlTypeFreeze,
  ControlTypeDown,
  ControlTypeUp,
} ControlType;

typedef enum {
  ButtonLeft,
  ButtonRight,
} SideButton;

typedef struct {
  ControlType type;
  SideButton button;
} ControlMessage;

typedef enum {
  TouchStateIdle,
  TouchStateFrozen,
  TouchStateLeftDown,
  TouchStateRightDown,
} TouchState;

static Window *s_window;
static TextLayer *s_text_layer;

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
  }
  return "";
}

static void prv_flush_control_queue(void);

static void prv_push_control(ControlType type, SideButton button) {
  uint8_t tail = (s_control_head + s_control_count) % CONTROL_QUEUE_CAPACITY;
  s_control_queue[tail].type = type;
  s_control_queue[tail].button = button;
  s_control_count++;
  prv_flush_control_queue();
}

static void prv_enqueue_control(ControlType type, SideButton button) {
  if (CONTROL_QUEUE_CAPACITY - s_control_count <= s_gesture_reserved_slots) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Control queue full, dropping %s", prv_control_type_name(type));
    return;
  }
  prv_push_control(type, button);
}

static void prv_enqueue_gesture_control(ControlType type, SideButton button) {
  if (s_gesture_reserved_slots == 0) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Missing gesture reservation, dropping %s",
            prv_control_type_name(type));
    return;
  }
  s_gesture_reserved_slots--;
  prv_push_control(type, button);
}

static void prv_write_control(DictionaryIterator *iter, const ControlMessage *message) {
  dict_write_cstring(iter, MESSAGE_KEY_TYPE, prv_control_type_name(message->type));
  if (message->type == ControlTypeDown || message->type == ControlTypeUp) {
    dict_write_cstring(iter, MESSAGE_KEY_BUTTON,
                       message->button == ButtonLeft ? "left" : "right");
  }
}

static void prv_flush_control_queue(void) {
  if (s_control_count == 0 || s_control_in_flight) {
    return;
  }
  DictionaryIterator *iter;
  if (app_message_outbox_begin(&iter) != APP_MSG_OK) {
    return;
  }
  const ControlMessage *message = &s_control_queue[s_control_head];
  prv_write_control(iter, message);
  if (app_message_outbox_send() != APP_MSG_OK) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Failed to send control %s", prv_control_type_name(message->type));
    return;
  }
  s_control_in_flight = true;
}

static void prv_outbox_sent(DictionaryIterator *iter, void *context) {
  if (s_control_in_flight) {
    s_control_head = (s_control_head + 1) % CONTROL_QUEUE_CAPACITY;
    s_control_count--;
    s_control_in_flight = false;
  }
  prv_flush_control_queue();
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_WARNING, "Outbox message failed: %d", reason);
  s_control_in_flight = false;
  prv_flush_control_queue();
}

static void prv_send_accel(int32_t x, int32_t y, int32_t z) {
  if (s_control_count > 0) {
    // Retry a stalled control send; accel never jumps ahead of pending controls.
    prv_flush_control_queue();
    return;
  }
  DictionaryIterator *iter;
  if (app_message_outbox_begin(&iter) != APP_MSG_OK) {
    return;
  }
  dict_write_cstring(iter, MESSAGE_KEY_TYPE, "accel");
  dict_write_int32(iter, MESSAGE_KEY_X, x);
  dict_write_int32(iter, MESSAGE_KEY_Y, y);
  dict_write_int32(iter, MESSAGE_KEY_Z, z);
  if (app_message_outbox_send() != APP_MSG_OK) {
    APP_LOG(APP_LOG_LEVEL_DEBUG, "Accel message dropped while outbox busy");
  }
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
  prv_send_accel(sum_x / (int32_t)num_samples, sum_y / (int32_t)num_samples,
                 sum_z / (int32_t)num_samples);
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
}

static void prv_touch_handler(const TouchEvent *event, void *context) {
  switch (event->type) {
    case TouchEvent_Touchdown:
      if (s_touch_state != TouchStateIdle) {
        break;
      }
      if (CONTROL_QUEUE_CAPACITY - s_control_count < TOUCH_GESTURE_CONTROL_SLOTS) {
        APP_LOG(APP_LOG_LEVEL_ERROR, "Control queue full, ignoring touch gesture");
        break;
      }
      s_touch_state = TouchStateFrozen;
      s_touch_start_x = event->x;
      s_touch_start_y = event->y;
      s_touch_last_x = event->x;
      s_touch_last_y = event->y;
      s_gesture_reserved_slots = TOUCH_GESTURE_CONTROL_SLOTS;
      prv_enqueue_gesture_control(ControlTypeFreeze, ButtonLeft);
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
      break;
  }
}

static void prv_select_click_handler(ClickRecognizerRef recognizer, void *context) {
  prv_enqueue_control(ControlTypeCenter, ButtonLeft);
}

static void prv_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select_click_handler);
}

static void prv_window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);
  s_text_layer = text_layer_create(GRect(0, bounds.size.h / 2 - 20, bounds.size.w, 40));
  text_layer_set_text(s_text_layer, "Select = center");
  text_layer_set_text_alignment(s_text_layer, GTextAlignmentCenter);
  text_layer_set_font(s_text_layer, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
  layer_add_child(window_layer, text_layer_get_layer(s_text_layer));
}

static void prv_window_unload(Window *window) {
  text_layer_destroy(s_text_layer);
  s_text_layer = NULL;
}

static void prv_init(void) {
  app_message_register_outbox_sent(prv_outbox_sent);
  app_message_register_outbox_failed(prv_outbox_failed);
  app_message_open(256, 256);

  // AppMessage round trips cap the accel stream at the single-slot outbox rate;
  // reduce the Bluetooth sniff interval for lower latency/throughput while open,
  // accepting the significant increase in Bluetooth power consumption.
  app_comm_set_sniff_interval(SNIFF_INTERVAL_REDUCED);

  s_touch_state = TouchStateIdle;

  s_window = window_create();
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
}

static void prv_deinit(void) {
  prv_cancel_touch_timer();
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
