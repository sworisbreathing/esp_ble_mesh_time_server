/*
 * SPDX-FileCopyrightText: 2026 Steven Swor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_networking_api.h"
#include "esp_ble_mesh_time_scene_model_api.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/projdefs.h"

#include "nvs.h"
#include "settings_nvs.h"

#include "esp_ble_mesh_time_server.h"

#define TZ_NAME_FORMAT "%+02d%02d"
#define TZ_FORMAT "<%s>%d:%02d"

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
typedef struct {
  uint8_t  time_role;
  uint8_t  uncertainty;
  uint8_t  time_authority;
  uint8_t  time_zone_offset_curr;
  uint8_t  time_zone_offset_new;
  uint8_t  tai_zone_change[5];
  uint16_t tai_utc_delta_curr;
  uint16_t tai_utc_delta_new;
  uint8_t  tai_delta_change[5];
} app_time_persist_state_t;

static const char *NVS_KEY = "ble_mesh_time";

static nvs_handle_t s_nvs_handle;

static app_time_persist_state_t persist_state = {
  .time_zone_offset_curr = TIME_ZONE_OFFSET_ZERO,
  .time_zone_offset_new = TIME_ZONE_OFFSET_ZERO,
  .tai_utc_delta_curr = TAI_DELTA_ZERO + DEFAULT_TAI_UTC_OFFSET,
  .tai_utc_delta_new = TAI_DELTA_ZERO + DEFAULT_TAI_UTC_OFFSET,
  .time_role = ESP_BLE_MESH_TIME_NONE,
};
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

static const char *TAG = "ble_mesh_time";

static volatile int64_t last_status_publish_ts = 0;

static esp_timer_handle_t propagate_time_status_timer;

static esp_ble_mesh_time_srv_t *time_server;

static esp_timer_handle_t tz_update_timer;

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
static esp_timer_handle_t tai_utc_delta_update_timer;
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

static inline struct timeval ble_mesh_time_to_timeval(const uint8_t *tai_seconds, const uint8_t subsecond, const uint16_t tai_utc_delta_curr) {
  // convert ble mesh tai seconds to epoch seconds
  time_t epoch_seconds = (time_t)TAI_UTC_EPOCH_SECONDS;
  epoch_seconds += (time_t) tai_seconds[0]       |
                   (time_t) tai_seconds[1] <<  8 |
                   (time_t) tai_seconds[2] << 16 |
                   (time_t) tai_seconds[3] << 24 |
                   (time_t) tai_seconds[4] << 32;
  // apply tai delta
  epoch_seconds -= (tai_utc_delta_curr - TAI_DELTA_ZERO);
  struct timeval res = {
    .tv_sec = epoch_seconds,
    .tv_usec = (suseconds_t) subsecond << 8,
  };
  return res;
}

static inline struct tm ble_mesh_time_to_tm(const uint8_t *tai_seconds, const uint8_t subsecond, const uint16_t tai_utc_delta_curr, const uint8_t time_zone_offset_curr) {
  struct timeval t = ble_mesh_time_to_timeval(tai_seconds, subsecond, tai_utc_delta_curr);
  struct tm res = {0};
  gmtime_r(&t.tv_sec, &res);
  return res;
}

static inline int64_t time_since_last_publish() {
  // TODO handle timer reset due to deep sleep
  return last_status_publish_ts == 0 ? INT64_MAX : esp_timer_get_time() - last_status_publish_ts;
}

static bool set_timezone(uint8_t timezone, const uint8_t *tai_zone_change, bool persist) {
  // cancel any previously scheduled timezone update
  // error checking not required here.
  esp_timer_stop(tz_update_timer);

  // update or schedule
  time_server->state->time.time_zone_offset_new = timezone;

  time_t delay = 0;
  struct timeval schedule;
  if (tai_zone_change != NULL) {
    if (!(
      tai_zone_change[0] == 0x00 &&
      tai_zone_change[1] == 0x00 &&
      tai_zone_change[2] == 0x00 &&
      tai_zone_change[3] == 0x00 &&
      tai_zone_change[4] == 0x00
    )) {
      schedule = ble_mesh_time_to_timeval(tai_zone_change, 0, time_server->state->time.tai_utc_delta_curr);
      struct timeval now;
      gettimeofday(&now, NULL);
      delay = schedule.tv_sec - now.tv_sec;
    }
  }

  if (delay > 0) {
    memcpy(time_server->state->time.tai_zone_change, tai_zone_change,  sizeof(time_server->state->time.tai_zone_change));
  } else {
    time_server->state->time.time_zone_offset_curr = timezone;
    memset(time_server->state->time.tai_zone_change, 0x00, sizeof(time_server->state->time.tai_zone_change));
  }

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  if (persist) {
    persist_state.time_zone_offset_new = timezone;
    persist_state.time_zone_offset_curr = time_server->state->time.time_zone_offset_curr;
    if (delay > 0) {
      memcpy(persist_state.tai_zone_change, tai_zone_change,  sizeof(persist_state.tai_zone_change));
    } else {
      persist_state.time_zone_offset_curr = timezone;
      memset(persist_state.tai_zone_change, 0x00, sizeof(persist_state.tai_zone_change));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(bt_mesh_save_settings(s_nvs_handle, NVS_KEY, (uint8_t *) &persist_state, sizeof(persist_state)));
  }
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

  bool result = false;
  if (delay > 0) {
    ESP_LOGI(TAG, "scheduling timezone update");
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(tz_update_timer, (uint64_t) delay * 1000000));
  } else {
    ESP_LOGI(TAG, "setting timezone");
    char tz_name_str[6];
    char tz_str[14];
    int16_t tz_offset = ((int16_t) timezone - TIME_ZONE_OFFSET_ZERO) * 15;
    int16_t tz_hrs = tz_offset / 60;
    int16_t tz_mins = tz_offset < 0 ? -1 * tz_offset % 60 : tz_offset % 60;
    int tz_name_len = sprintf(tz_name_str, TZ_NAME_FORMAT, tz_hrs, tz_mins);
    if (tz_name_len >= 0) {
      int tz_len = sprintf(tz_str, TZ_FORMAT, tz_name_str, -1 * tz_hrs, tz_mins);
      if (tz_len >= 0) {
        if (setenv("TZ", tz_str, 1) == 0) {
          tzset();
          if (strncmp(tz_name_str, tzname[0], tz_name_len) == 0) {
            result = true;
          }
        }
        if (result) {
          ESP_LOGI(TAG, "time zone updated to %s (%s)", tz_str, tzname[0]);
        } else {
          ESP_LOGW(TAG, "failed to set TZ=%s. tzname[0]=%s", tz_str, tzname[0]);
        }
      } else {
        ESP_LOGW(TAG, "failed to set timezone string: " TZ_FORMAT ": %d", tz_name_str, tz_hrs, tz_mins, errno);
      }
    } else {
      ESP_LOGW(TAG, "failed to set tzname string: " TZ_NAME_FORMAT ": %d", tz_hrs, tz_mins, errno);
    }
  }
  return result;
}

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
static void set_tai_utc_delta(uint16_t tai_utc_delta, const uint8_t *tai_delta_change, bool persist) {
  // cancel any previously scheduled delta update
  // error checking not required here.
  esp_timer_stop(tai_utc_delta_update_timer);

  // update or schedule
  time_server->state->time.tai_utc_delta_new = tai_utc_delta;

  time_t delay = 0;
  struct timeval schedule;
  if (tai_delta_change != NULL) {
    if (!(
      tai_delta_change[0] == 0x00 &&
      tai_delta_change[1] == 0x00 &&
      tai_delta_change[2] == 0x00 &&
      tai_delta_change[3] == 0x00 &&
      tai_delta_change[4] == 0x00
    )) {
      schedule = ble_mesh_time_to_timeval(tai_delta_change, 0, time_server->state->time.tai_utc_delta_curr);
      struct timeval now;
      gettimeofday(&now, NULL);
      delay = schedule.tv_sec - now.tv_sec;
    }
  }

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  if (persist) {
    persist_state.tai_utc_delta_new = tai_utc_delta;
    persist_state.tai_utc_delta_curr = time_server->state->time.tai_utc_delta_curr;
    if (delay > 0) {
      memcpy(persist_state.tai_delta_change, tai_delta_change,  sizeof(persist_state.tai_delta_change));
    } else {
      persist_state.tai_utc_delta_curr = tai_utc_delta;
      memset(persist_state.tai_delta_change, 0x00, sizeof(persist_state.tai_delta_change));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(bt_mesh_save_settings(s_nvs_handle, NVS_KEY, (uint8_t *) &persist_state, sizeof(persist_state)));
  }
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

  if (delay > 0) {
    memcpy(time_server->state->time.tai_delta_change, tai_delta_change,  sizeof(time_server->state->time.tai_delta_change));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(tai_utc_delta_update_timer, (uint64_t) delay * 1000000));
  } else {
    time_server->state->time.tai_utc_delta_curr = tai_utc_delta;
    memset(time_server->state->time.tai_delta_change, 0x00, sizeof(time_server->state->time.tai_delta_change));
  }
}
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

static bool set_time(uint8_t *tai_seconds, uint8_t subsecond, uint8_t uncertainty, uint16_t time_authority, uint16_t tai_utc_delta_curr, uint8_t time_zone_offset_curr) {
  bool res = false;
  bool has_pending_tz_update = false;
#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
  bool has_pending_tai_delta_update = false;
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */
  if (!(
    tai_seconds[0] == 0x00 &&
    tai_seconds[1] == 0x00 &&
    tai_seconds[2] == 0x00 &&
    tai_seconds[3] == 0x00 &&
    tai_seconds[4] == 0x00
  )) {
    has_pending_tz_update = esp_timer_is_active(tz_update_timer);

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
    has_pending_tai_delta_update = esp_timer_is_active(tai_utc_delta_update_timer);
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

    char err_str[6];
    struct timeval t = ble_mesh_time_to_timeval(tai_seconds, subsecond, tai_utc_delta_curr);
    if (settimeofday(&t, NULL) != 0) {
      strerror_r(errno, err_str, sizeof(err_str));
      ESP_LOGE(TAG, "failed to set system time: %s", err_str);
      return false;
    }

    res = true;
#if ESP_LOG_ENABLED(ESP_LOG_INFO)
    if (esp_log_level_get(TAG) >= ESP_LOG_INFO) {
      struct tm t1 = {0};
      localtime_r(&t.tv_sec, &t1);
      char time_str[64];
      strftime(time_str, sizeof(time_str), "%F %T%z", &t1);
      ESP_LOGI(TAG, "time set: %s", time_str);
    }
#endif
  }

  memcpy(time_server->state->time.tai_seconds, tai_seconds, 5);
  time_server->state->time.subsecond = subsecond;
  time_server->state->time.uncertainty = uncertainty;
  time_server->state->time.time_authority = time_authority;
  time_server->state->time.time_zone_offset_curr = time_zone_offset_curr;

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
  time_server->state->time.tai_utc_delta_curr = tai_utc_delta_curr;
  persist_state.tai_utc_delta_curr = tai_utc_delta_curr;
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  persist_state.time_zone_offset_curr = time_zone_offset_curr;
  persist_state.uncertainty = uncertainty;
  persist_state.time_authority = time_authority;
  ESP_ERROR_CHECK_WITHOUT_ABORT(bt_mesh_save_settings(s_nvs_handle, NVS_KEY, (uint8_t *) &persist_state, sizeof(persist_state)));
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

  if (has_pending_tz_update) {
    set_timezone(time_server->state->time.time_zone_offset_new, time_server->state->time.tai_zone_change, true);
  }

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
  if (has_pending_tai_delta_update) {
    set_tai_utc_delta(time_server->state->time.tai_utc_delta_new, time_server->state->time.tai_delta_change, true);
  }
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

  return res;
}

static void tz_update_timer_cb(void *args) {
  ESP_LOGI(TAG, "updating timezone from timer schedule");
  set_timezone(time_server->state->time.time_zone_offset_new, NULL, true);
}

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
static void tai_utc_delta_update_timer_cb(void *args) {
  ESP_LOGI(TAG, "updating tai-utc delta from timer schedule");
  set_tai_utc_delta(time_server->state->time.tai_utc_delta_new, NULL, true);
}
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

static inline void populate_time_status(esp_ble_mesh_time_status_cb_t *time_status) {
  struct timeval tm = {0};
  char err_str[6];
  if (gettimeofday(&tm, NULL) != 0) {
    strerror_r(errno, err_str, sizeof(err_str));
    ESP_LOGE(TAG, "failed to get current system time for time status: %s", err_str);
    return;
  }

  tm.tv_sec -= TAI_UTC_EPOCH_SECONDS;
  tm.tv_sec += (time_server->state->time.tai_utc_delta_curr - TAI_DELTA_ZERO);
  time_status->tai_seconds[0] = (uint8_t) tm.tv_sec;
  time_status->tai_seconds[1] = (uint8_t) (tm.tv_sec >> 8);
  time_status->tai_seconds[2] = (uint8_t) (tm.tv_sec >> 16);
  time_status->tai_seconds[3] = (uint8_t) (tm.tv_sec >> 24);
  time_status->tai_seconds[4] = (uint8_t) (tm.tv_sec >> 32);
  time_status->sub_second = (uint8_t) (tm.tv_usec >> 8);
  time_status->time_authority = time_server->state->time.time_authority;
  time_status->uncertainty = time_server->state->time.uncertainty + 3;
  time_status->time_zone_offset = time_server->state->time.time_zone_offset_curr;
  time_status->tai_utc_delta = time_server->state->time.tai_utc_delta_curr;
}

static void time_relay_propagate_timer_cb(void *args) {
  if (time_server == NULL || time_server->model == NULL || time_server->model->pub == NULL || time_server->state == NULL) {
    ESP_LOGE(TAG, "cannot propagate time status because time server is not properly initialised");
    return;
  }

  if (
    time_server->state->time_role == ESP_BLE_MESH_TIME_RELAY &&
    time_server->model->pub->publish_addr != ESP_BLE_MESH_ADDR_UNASSIGNED &&
    time_since_last_publish() > 30000000
  ) {
    esp_ble_mesh_time_status_cb_t time_status = {0};

    ESP_LOGI(TAG, "time relay re-publishing time status");

    // send time status
    populate_time_status(&time_status);
    uint8_t prev_ttl = time_server->model->pub->ttl;
    time_server->model->pub->ttl = 0;
    esp_ble_mesh_model_publish(time_server->model, ESP_BLE_MESH_MODEL_OP_TIME_STATUS, sizeof(time_status), (uint8_t *) &time_status, ROLE_NODE);
    time_server->model->pub->ttl = prev_ttl;

    // update last publish time
    last_status_publish_ts = esp_timer_get_time();
  }
}

static void handle_time_msg(esp_ble_mesh_model_t *model,
  esp_ble_mesh_msg_ctx_t *ctx,
  esp_ble_mesh_time_scene_server_cb_value_t *value) {
    esp_ble_mesh_time_status_cb_t time_status = {0};
    esp_ble_mesh_time_zone_status_cb_t tz_status_msg = {0};
    esp_ble_mesh_tai_utc_delta_status_cb_t tai_delta_status_msg = {0};
    esp_ble_mesh_time_role_status_cb_t time_role_status_msg = {0};
    switch(ctx->recv_op) {
      case ESP_BLE_MESH_MODEL_OP_TIME_SET:
        set_time(value->set.time.tai_seconds,
          value->set.time.subsecond,
          value->set.time.uncertainty,
          value->set.time.time_authority,
          value->set.time.tai_utc_delta,
          value->set.time.time_zone_offset);
        __attribute__ ((fallthrough));
      case ESP_BLE_MESH_MODEL_OP_TIME_GET:
        populate_time_status(&time_status);
        esp_ble_mesh_server_model_send_msg(model, ctx, ESP_BLE_MESH_MODEL_OP_TIME_STATUS, sizeof(time_status), (uint8_t *) &time_status);
        break;
      case ESP_BLE_MESH_MODEL_OP_TIME_ZONE_SET:
        set_timezone(value->set.time_zone.time_zone_offset_new, value->set.time_zone.tai_zone_change, true);
        __attribute__ ((fallthrough));
      case ESP_BLE_MESH_MODEL_OP_TIME_ZONE_GET:
        tz_status_msg.time_zone_offset_curr = time_server->state->time.time_zone_offset_curr;
        tz_status_msg.time_zone_offset_new = time_server->state->time.time_zone_offset_new;
        memcpy(tz_status_msg.tai_zone_change, &time_server->state->time.tai_zone_change,  sizeof(tz_status_msg.tai_zone_change));
        esp_ble_mesh_server_model_send_msg(model, ctx, ESP_BLE_MESH_MODEL_OP_TIME_ZONE_STATUS, sizeof(tz_status_msg), (uint8_t *) &tz_status_msg);
        break;
      case ESP_BLE_MESH_MODEL_OP_TAI_UTC_DELTA_SET:
#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
        set_tai_utc_delta(value->set.tai_utc_delta.tai_utc_delta_new, value->set.tai_utc_delta.tai_delta_change, true);
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */
        __attribute__ ((fallthrough));
      case ESP_BLE_MESH_MODEL_OP_TAI_UTC_DELTA_GET:
        memcpy(tai_delta_status_msg.tai_delta_change, time_server->state->time.tai_delta_change, sizeof(tai_delta_status_msg.tai_delta_change));
        tai_delta_status_msg.tai_utc_delta_curr = time_server->state->time.tai_utc_delta_curr;
        tai_delta_status_msg.tai_utc_delta_new = time_server->state->time.tai_utc_delta_new;
        tai_delta_status_msg.padding_1 = 0b0;
        tai_delta_status_msg.padding_2 = 0b0;
        esp_ble_mesh_server_model_send_msg(model, ctx, ESP_BLE_MESH_MODEL_OP_TAI_UTC_DELTA_STATUS, sizeof(tai_delta_status_msg), (uint8_t *) &tai_delta_status_msg);
        break;
      case ESP_BLE_MESH_MODEL_OP_TIME_ROLE_SET:
        time_server->state->time_role = value->set.time_role.time_role;

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
        persist_state.time_role = value->set.time_role.time_role;
        ESP_ERROR_CHECK_WITHOUT_ABORT(bt_mesh_save_settings(s_nvs_handle, NVS_KEY, (uint8_t *) &persist_state, sizeof(persist_state)));
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

        __attribute__ ((fallthrough));
      case ESP_BLE_MESH_MODEL_OP_TIME_ROLE_GET:
        time_role_status_msg.time_role = time_server->state->time_role;
        esp_ble_mesh_server_model_send_msg(model, ctx, ESP_BLE_MESH_MODEL_OP_TIME_ROLE_STATUS, sizeof(time_role_status_msg), (uint8_t *) &time_role_status_msg);
        break;
      case ESP_BLE_MESH_MODEL_OP_TIME_STATUS:
        if (time_server->state->time_role == ESP_BLE_MESH_TIME_RELAY ||
          time_server->state->time_role == ESP_BLE_MESH_TIME_CLIENT) {
            if (set_time(value->status.time_status.tai_seconds,
              value->status.time_status.subsecond,
              value->status.time_status.uncertainty,
              value->status.time_status.time_authority,
              value->status.time_status.tai_utc_delta,
              value->status.time_status.time_zone_offset)
            ) {
              ESP_LOGI(TAG, "time updated from time status message");
              if (
                time_server->state->time_role == ESP_BLE_MESH_TIME_RELAY &&
                time_server->model->pub->publish_addr != ESP_BLE_MESH_ADDR_UNASSIGNED &&
                time_since_last_publish() > 30000000 &&
                !esp_timer_is_active(propagate_time_status_timer)
              ) {
                ESP_LOGI(TAG, "time relay scheduling time status propagation");

                // random delay 20-50ms as per ble mesh spec, section 5.3.1.2.3
                uint64_t delay_us = 20000 + (esp_random() % 30000);

                esp_timer_start_once(propagate_time_status_timer, delay_us);
              }
            }
        } else {
          ESP_LOGI(TAG, "ignoring time status message because time role is 0x%02x", time_server->state->time_role);
        }
        break;
      default:
        ESP_LOGW(TAG, "unhandled time opcode 0x%04" PRIx32, ctx->recv_op);
    }
  }

void ble_mesh_time_scene_server_cb(esp_ble_mesh_time_scene_server_cb_event_t event, esp_ble_mesh_time_scene_server_cb_param_t *param) {
  ESP_LOGD(TAG, "event 0x%02x, opcode 0x%04" PRIx32 ", src 0x%04x, dst 0x%04x",
      event, param->ctx.recv_op, param->ctx.addr, param->ctx.recv_dst);
  switch(event) {
    case ESP_BLE_MESH_TIME_SCENE_SERVER_STATE_CHANGE_EVT:
      ESP_LOGI(TAG, "ESP_BLE_MESH_TIME_SCENE_SERVER_STATE_CHANGE_EVT");
      if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_SET) {
        set_time(param->value.state_change.time_set.tai_seconds,
          param->value.state_change.time_set.subsecond,
          param->value.state_change.time_set.uncertainty,
          param->value.state_change.time_set.time_authority,
          param->value.state_change.time_set.tai_utc_delta_curr,
          param->value.state_change.time_set.time_zone_offset_curr);
      } else {
        ESP_LOGW(TAG, "time server state change event received for unknown opcode 0x%04" PRIx32, param->ctx.recv_op);
      }
      break;
    case ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_GET_MSG_EVT:
      ESP_LOGI(TAG, "ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_GET_MSG_EVT");
      if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TAI_UTC_DELTA_GET ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_GET          ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_ROLE_GET     ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_ZONE_GET
      ) {
        handle_time_msg(param->model, &param->ctx, &param->value);
      } else {
        ESP_LOGW(TAG, "time server get event received for unknown opcode 0x%04" PRIx32, param->ctx.recv_op);
      }
      break;
    case ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_SET_MSG_EVT:
      ESP_LOGI(TAG, "ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_SET_MSG_EVT");
      if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_SET          ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_ZONE_SET     ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TAI_UTC_DELTA_SET ||
          param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_ROLE_SET
      ) {
        handle_time_msg(param->model, &param->ctx, &param->value);
      } else {
        ESP_LOGW(TAG, "time server set event received for unknown opcode 0x%04" PRIx32, param->ctx.recv_op);
      }
      break;
    case ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_STATUS_MSG_EVT:
      ESP_LOGI(TAG, "ESP_BLE_MESH_TIME_SCENE_SERVER_RECV_STATUS_MSG_EVT");
      if (param->ctx.recv_op == ESP_BLE_MESH_MODEL_OP_TIME_STATUS) {
        handle_time_msg(param->model, &param->ctx, &param->value);
      } else {
        ESP_LOGW(TAG, "time server status event received for unknown opcode 0x%04" PRIx32, param->ctx.recv_op);
      }
      break;
    default:
      ESP_LOGE(TAG, "Unknown time scene server event 0x%02x", event);
      break;
  }
}

void oob_time_updated(uint8_t uncertainty) {
  ESP_LOGI(TAG, "time updated from oob source with uncertainty %u", uncertainty);
  time_server->state->time.uncertainty = uncertainty;
  time_server->state->time.time_authority = 1;
  if (
    (time_server->state->time_role == ESP_BLE_MESH_TIME_RELAY || time_server->state->time_role == ESP_BLE_MESH_TIME_AUTHORITY) &&
    time_server->model->pub->publish_addr != ESP_BLE_MESH_ADDR_UNASSIGNED &&
    time_since_last_publish() > 30000000
  ) {
    ESP_LOGI(TAG, "publishing time status");
    // send time status
    esp_ble_mesh_time_status_cb_t time_status = {0};
    populate_time_status(&time_status);
    uint8_t prev_ttl = time_server->model->pub->ttl;
    time_server->model->pub->ttl = 0;
    esp_ble_mesh_model_publish(time_server->model, ESP_BLE_MESH_MODEL_OP_TIME_STATUS, sizeof(time_status), (uint8_t *) &time_status, ROLE_NODE);
    time_server->model->pub->ttl = prev_ttl;

    // update last publish time
    last_status_publish_ts = esp_timer_get_time();
  }
}

esp_err_t ble_mesh_time_init(esp_ble_mesh_time_server_config_t config) {
  if (config.time_server == NULL || config.time_setup_server == NULL) {
    ESP_LOGE(TAG, "time server and/or time setup server were NULL");
    return ESP_ERR_INVALID_ARG;
  }
  if (config.time_server->state == NULL || config.time_setup_server->state == NULL) {
    ESP_LOGE(TAG, "time server and/or time setup server have NULL state");
    return ESP_ERR_INVALID_ARG;
  }
  if (config.time_server->state != config.time_setup_server->state) {
    ESP_LOGE(TAG, "time server and time setup server must have the same state");
    return ESP_ERR_INVALID_ARG;
  }

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  s_nvs_handle = config.nvs_handle;
#endif

  time_server = config.time_server;

  esp_timer_create_args_t timer_opts = {
    .name = "esp_ble_mesh_tz_upd",
    .skip_unhandled_events = false,
    .dispatch_method = ESP_TIMER_TASK,
    .callback = tz_update_timer_cb,
  };
  ESP_RETURN_ON_ERROR(esp_timer_create(&timer_opts, &tz_update_timer), TAG, "failed to create tz update timer");

  timer_opts.name = "esp_ble_mesh_tm_rly";
  timer_opts.callback = time_relay_propagate_timer_cb;
  ESP_RETURN_ON_ERROR(esp_timer_create(&timer_opts, &propagate_time_status_timer), TAG, "failed to create time relay propagation timer");

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
    timer_opts.name = "esp_ble_mesh_tai_utc_upd";
    timer_opts.callback = tai_utc_delta_update_timer_cb;
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_opts, &tai_utc_delta_update_timer), TAG, "failed to create tai-utc delta update timer");
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  bool exist;
  ESP_RETURN_ON_ERROR(bt_mesh_load_settings((bt_mesh_nvs_handle_t) s_nvs_handle, NVS_KEY, (uint8_t *)&persist_state, sizeof(persist_state), &exist), TAG, "failed to restore time server state from nvs flash");

  if (exist) {
    time_server->state->time_role = persist_state.time_role;
    time_server->state->time.time_authority = persist_state.time_authority;
    time_server->state->time.time_zone_offset_curr = persist_state.time_zone_offset_curr;
    time_server->state->time.time_zone_offset_new = persist_state.time_zone_offset_new;
    time_server->state->time.uncertainty = persist_state.uncertainty;
    memcpy(time_server->state->time.tai_zone_change, persist_state.tai_zone_change, sizeof(persist_state.tai_zone_change));

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
    time_server->state->time.tai_utc_delta_curr = persist_state.tai_utc_delta_curr;
    time_server->state->time.tai_utc_delta_new = persist_state.tai_utc_delta_new;
    memcpy(time_server->state->time.tai_delta_change, persist_state.tai_delta_change, sizeof(persist_state.tai_delta_change));
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

    // update current timezone
    set_timezone(persist_state.time_zone_offset_curr, NULL, false);

    //reschedule tz update
    if (!(persist_state.tai_zone_change[0] == 0x00 &&
          persist_state.tai_zone_change[1] == 0x00 &&
          persist_state.tai_zone_change[2] == 0x00 &&
          persist_state.tai_zone_change[3] == 0x00 &&
          persist_state.tai_zone_change[4] == 0x00
    )) {
      set_timezone(persist_state.time_zone_offset_new, persist_state.tai_zone_change, false);
    } else {
      esp_timer_stop_blocking(tz_update_timer, pdMS_TO_TICKS(1000));
      time_server->state->time.time_zone_offset_new = time_server->state->time.time_zone_offset_curr;
      memset(time_server->state->time.tai_zone_change, 0x00, sizeof(time_server->state->time.tai_zone_change));
    }

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
    // update tai-utc delta
    set_tai_utc_delta(persist_state.tai_utc_delta_curr, NULL, false);

    // reschedule tai-utc delta update
    if (!(persist_state.tai_delta_change[0] == 0x00 &&
          persist_state.tai_delta_change[1] == 0x00 &&
          persist_state.tai_delta_change[2] == 0x00 &&
          persist_state.tai_delta_change[3] == 0x00 &&
          persist_state.tai_delta_change[4] == 0x00
    )) {
      set_tai_utc_delta(persist_state.tai_utc_delta_new, persist_state.tai_delta_change, false);
    } else {
      esp_timer_stop_blocking(tai_utc_delta_update_timer, pdMS_TO_TICKS(1000));
      time_server->state->time.tai_utc_delta_new = time_server->state->time.tai_utc_delta_curr;
      memset(time_server->state->time.tai_delta_change, 0x00, sizeof(time_server->state->time.tai_delta_change));
    }
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */
  }
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

  return ESP_OK;

}

esp_err_t ble_mesh_time_deinit() {
  /*
   * TODO decide how to propagate errors here.
   * we need to do all of the things here on a best effort basis
   */
  esp_timer_stop_blocking(tz_update_timer, pdMS_TO_TICKS(1000));
  esp_timer_delete(tz_update_timer);

  esp_timer_stop_blocking(propagate_time_status_timer, pdMS_TO_TICKS(1000));
  esp_timer_delete(propagate_time_status_timer);

#if CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE
  esp_timer_stop_blocking(tai_utc_delta_update_timer, pdMS_TO_TICKS(1000));
  esp_timer_delete(tai_utc_delta_update_timer);
#endif /* CONFIG_ESP_BLE_MESH_TIME_UTC_DELTA_ENABLE */

  time_server = NULL;

#if CONFIG_ESP_BLE_MESH_TIME_SETTINGS
  ESP_RETURN_ON_ERROR(bt_mesh_settings_erase_key(s_nvs_handle, NVS_KEY), TAG, "failed to erase persisted nvs time");
  s_nvs_handle = 0;
#endif /* CONFIG_ESP_BLE_MESH_TIME_SETTINGS */

  return ESP_OK;
}
