// Copyright 2026
// SPDX-License-Identifier: Apache-2.0
//
// Phase 1 connection lifecycle: Hello/DeviceInfo/ListEntities/Ping/Disconnect
// only. Single connection at a time, blocking I/O in a dedicated task --
// mirrors the model components/wyoming_c_satellite already used
// successfully on this device, not a novel design.

#include "esphome_api/esphome_api.h"
#include "esphome_api/esphome_frame.h"
#include "esphome_api/esphome_proto.h"
#include "esphome_api/pb_wire.h"

#include <string.h>
#include <errno.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
#include <aos/kernel.h>
#include <ulog/ulog.h>

#define TAG "esphome_api"

#define ESPB_PORT 6053
// Bumped from 512 after a real pipeline run against HA closed the
// connection with "malformed/oversized frame" -- some inbound message (not
// yet pinned down exactly which) exceeded that. rx_buf is `static`, so this
// costs BSS, not the 4096-byte esphome_api task stack.
#define ESPB_RX_BUF_SIZE 4096
#define ESPB_TX_BUF_SIZE 512

static esphome_api_device_info_t s_device_info;
static volatile bool s_va_subscribed = false;
static volatile uint32_t s_va_flags = 0;
static volatile uint32_t s_peer_addr = 0;
static esphome_api_subscription_cb_t s_subscription_cb = NULL;
static esphome_api_announce_cb_t s_announce_cb = NULL;
static esphome_api_timer_cb_t s_timer_cb = NULL;
static esphome_api_media_command_cb_t s_media_cb = NULL;
static esphome_api_time_cb_t s_time_cb = NULL;
static esphome_api_alarms_cb_t s_alarms_cb = NULL;
#define ESPB_SET_ALARMS_KEY 0x414C524Du
static esphome_api_dnd_cb_t s_dnd_cb = NULL;
static volatile bool s_dnd = false;
#define ESPB_DND_KEY 0x444E4421u
static const esphome_api_counter_t *s_counters = NULL;
static int s_counter_count = 0;
static volatile uint32_t s_counter_values[ESPHOME_API_MAX_COUNTERS];
#define ESPB_COUNTER_KEY 0x434E5400u // + index
#define ESPB_BUTTON_KEY  0x42544E21u
#define ESPB_PRESS        "press"
#define ESPB_DOUBLE_PRESS "double_press"

// Only one entity exists, so any constant works as its key.
#define ESPB_MEDIA_PLAYER_KEY 0x50494E45u
static volatile bool s_states_subscribed = false;
static volatile uint32_t s_media_state = ESPB_MEDIA_STATE_IDLE;
static volatile float s_media_volume = 0.0f;
static volatile bool s_media_muted = false;

// Single-connection model (see esphome_server_task) -- connfd of the one
// currently connected client, or -1 if none. Lets esphome_api_send_voice_
// assistant_start() write onto the connection from a different task than
// the one blocked reading it in handle_connection().
static volatile int s_active_connfd = -1;
static aos_sem_t s_va_response_sem;
static bool s_va_response_sem_ready = false;
static volatile bool s_va_response_pending = false;
static volatile uint32_t s_va_response_port = 0;
static volatile bool s_va_response_error = false;

void esphome_api_set_device_info(const esphome_api_device_info_t *info)
{
    s_device_info = *info;
}

bool esphome_api_voice_assistant_subscribed(void)
{
    return s_va_subscribed;
}

void esphome_api_set_subscription_callback(esphome_api_subscription_cb_t cb)
{
    s_subscription_cb = cb;
}

void esphome_api_set_announce_callback(esphome_api_announce_cb_t cb)
{
    s_announce_cb = cb;
}

void esphome_api_set_timer_callback(esphome_api_timer_cb_t cb)
{
    s_timer_cb = cb;
}

uint32_t esphome_api_get_peer_addr(void)
{
    return s_peer_addr;
}

static void set_subscribed(bool subscribed, uint32_t flags)
{
    bool changed = s_va_subscribed != subscribed;
    s_va_subscribed = subscribed;
    s_va_flags = subscribed ? flags : 0;
    if (changed && s_subscription_cb) {
        s_subscription_cb(subscribed);
    }
}

uint32_t esphome_api_voice_assistant_flags(void)
{
    return s_va_flags;
}

static bool send_message(esphome_frame_io_t *io, uint32_t msg_type, const uint8_t *payload, size_t len)
{
    if (esphome_frame_write(io, msg_type, payload, len) != 0) {
        LOGW(TAG, "write failed for msg_type %u, errno=%d", (unsigned)msg_type, errno);
        return false;
    }
    return true;
}

static bool send_empty(esphome_frame_io_t *io, uint32_t msg_type)
{
    return send_message(io, msg_type, NULL, 0);
}

static void handle_hello(esphome_frame_io_t *io, const uint8_t *payload, size_t len)
{
    // We don't need anything out of HelloRequest right now beyond logging
    // who's connecting; decode just enough to do that.
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    char client_info[48] = {0};
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_HELLO_REQ_F_CLIENT_INFO && f.wire_type == PB_WIRE_TYPE_LEN) {
            pb_field_to_cstr(&f, client_info, sizeof(client_info));
        }
    }
    LOGI(TAG, "HelloRequest from '%s'", client_info);

    uint8_t buf[ESPB_TX_BUF_SIZE];
    size_t n = 0;
    // API version 1.10: high enough that HA doesn't warn about an ancient
    // client, without claiming a specific ESPHome release's exact feature
    // set.
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_HELLO_RESP_F_API_VER_MAJOR, 1);
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_HELLO_RESP_F_API_VER_MINOR, 10);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_HELLO_RESP_F_SERVER_INFO, s_device_info.version);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_HELLO_RESP_F_NAME, s_device_info.name);
    send_message(io, ESPB_MSG_HELLO_RESPONSE, buf, n);
}

// We advertise uses_password=false in DeviceInfoResponse, but aioesphomeapi
// still sends ConnectRequest regardless and expects a matching
// ConnectResponse per the protocol spec. Found unhandled (logged as
// "unhandled msg_type 3") while first testing against real HA 2026.9.2 --
// the connection stayed usable without it in that test, but this closes the
// gap rather than relying on that being true across client versions.
static void handle_connect(esphome_frame_io_t *io)
{
    uint8_t buf[8];
    size_t n = 0;
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_CONNECT_RESP_F_INVALID_PASSWORD, false);
    send_message(io, ESPB_MSG_CONNECT_RESPONSE, buf, n);
}

static void handle_subscribe_voice_assistant(esphome_frame_io_t *io, const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    bool subscribe = false;
    uint32_t flags = 0;
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_SUB_VA_F_SUBSCRIBE && f.wire_type == PB_WIRE_TYPE_VARINT) {
            subscribe = f.varint_value != 0;
        } else if (f.field_number == ESPB_SUB_VA_F_FLAGS && f.wire_type == PB_WIRE_TYPE_VARINT) {
            flags = (uint32_t)f.varint_value;
        }
    }
    if (subscribe) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        if (getpeername(io->fd, (struct sockaddr *)&peer, &peer_len) == 0) {
            s_peer_addr = peer.sin_addr.s_addr;
        }
    }
    set_subscribed(subscribe, flags);
    LOGI(TAG, "SubscribeVoiceAssistantRequest: subscribe=%d flags=0x%x", (int)subscribe, (unsigned)flags);
}

// Reports the one fixed, built-in on-device wake word (see the "alexa"
// wsat_wake config in app/src/wyoming/wyoming.c) -- this device has no
// runtime-selectable wake-word set, so available == active, always. Without
// this response HA's ESPHome integration leaves the "Aktivierungswort" and
// "Assist-Satellit" entities stuck on "unavailable" (observed against real
// HA 2026.9.2).
static void handle_voice_assistant_config(esphome_frame_io_t *io)
{
    uint8_t ww_buf[64];
    size_t ww_n = 0;
    pbw_write_string_field(ww_buf, sizeof(ww_buf), &ww_n, ESPB_VA_WAKE_WORD_F_ID, "alexa");
    pbw_write_string_field(ww_buf, sizeof(ww_buf), &ww_n, ESPB_VA_WAKE_WORD_F_WAKE_WORD, "Alexa");
    pbw_write_string_field(ww_buf, sizeof(ww_buf), &ww_n, ESPB_VA_WAKE_WORD_F_TRAINED_LANGUAGES, "en");

    uint8_t buf[ESPB_TX_BUF_SIZE];
    size_t n = 0;
    pbw_write_submessage_field(buf, sizeof(buf), &n, ESPB_VA_CONFIG_RESP_F_AVAILABLE_WAKE_WORDS, ww_buf, ww_n);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_VA_CONFIG_RESP_F_ACTIVE_WAKE_WORDS, "alexa");
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_VA_CONFIG_RESP_F_MAX_ACTIVE_WAKE_WORDS, 1);
    send_message(io, ESPB_MSG_VOICE_ASSISTANT_CONFIG_RESPONSE, buf, n);
}

static void handle_voice_assistant_response(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    uint32_t port = 0;
    bool error = false;
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_VA_RESP_F_PORT && f.wire_type == PB_WIRE_TYPE_VARINT) {
            port = (uint32_t)f.varint_value;
        } else if (f.field_number == ESPB_VA_RESP_F_ERROR && f.wire_type == PB_WIRE_TYPE_VARINT) {
            error = f.varint_value != 0;
        }
    }
    LOGI(TAG, "VoiceAssistantResponse: port=%u error=%d", (unsigned)port, (int)error);
    s_va_response_port = port;
    s_va_response_error = error;
    if (s_va_response_pending) {
        s_va_response_pending = false;
        aos_sem_signal(&s_va_response_sem);
    }
}

bool esphome_api_send_voice_assistant_start(const char *conversation_id, uint32_t flags,
                                             uint32_t timeout_ms, uint32_t *out_port, bool *out_error)
{
    int connfd = s_active_connfd;
    if (connfd < 0) {
        LOGW(TAG, "send_voice_assistant_start: no active connection");
        return false;
    }
    if (!s_va_response_sem_ready) {
        aos_sem_new(&s_va_response_sem, 0);
        s_va_response_sem_ready = true;
    }
    // Drain any stale signal left over from a previous call that timed out
    // after its response finally arrived, so we don't return instantly on
    // a response that isn't actually ours.
    while (aos_sem_wait(&s_va_response_sem, 0) == 0) { }

    uint8_t buf[128];
    size_t n = 0;
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_VA_REQ_F_START, true);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_VA_REQ_F_CONVERSATION_ID, conversation_id ? conversation_id : "");
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_VA_REQ_F_FLAGS, flags);

    esphome_frame_io_t io = { .fd = connfd };
    s_va_response_pending = true;
    if (!send_message(&io, ESPB_MSG_VOICE_ASSISTANT_REQUEST, buf, n)) {
        s_va_response_pending = false;
        return false;
    }

    if (aos_sem_wait(&s_va_response_sem, timeout_ms) != 0) {
        s_va_response_pending = false;
        LOGW(TAG, "send_voice_assistant_start: timed out waiting for VoiceAssistantResponse");
        return false;
    }

    if (out_port) *out_port = s_va_response_port;
    if (out_error) *out_error = s_va_response_error;
    return true;
}

// Generous headroom over the app's actual chunk size (1600 bytes today) --
// this is a generic component, so it doesn't know the app's chunking, just
// refuses anything that would overflow its static scratch buffer.
#define ESPB_VA_AUDIO_TX_MAX_CHUNK 4000

bool esphome_api_send_voice_assistant_audio(const uint8_t *data, size_t len, bool end)
{
    int connfd = s_active_connfd;
    if (connfd < 0) {
        return false;
    }
    if (len > ESPB_VA_AUDIO_TX_MAX_CHUNK) {
        LOGW(TAG, "send_voice_assistant_audio: chunk too large (%u > %u), dropping",
             (unsigned)len, (unsigned)ESPB_VA_AUDIO_TX_MAX_CHUNK);
        return false;
    }
    esphome_frame_io_t io = { .fd = connfd };
    size_t n = 0;
    if (data == NULL || len == 0) {
        // The end marker comes from another task than the audio chunks, so it
        // must not touch their static buffer.
        uint8_t end_buf[4];
        pbw_write_bool_field(end_buf, sizeof(end_buf), &n, ESPB_VA_AUDIO_F_END, end);
        return send_message(&io, ESPB_MSG_VOICE_ASSISTANT_AUDIO, end_buf, n);
    }
    static uint8_t buf[ESPB_VA_AUDIO_TX_MAX_CHUNK + 16];
    pbw_write_bytes_field(buf, sizeof(buf), &n, ESPB_VA_AUDIO_F_DATA, data, len);
    if (end) {
        pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_VA_AUDIO_F_END, true);
    }
    return send_message(&io, ESPB_MSG_VOICE_ASSISTANT_AUDIO, buf, n);
}

static void handle_timer_event(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    uint32_t event = ESPB_VA_TIMER_STARTED; // proto3 omits the zero value
    uint32_t left = 0;
    bool active = false;
    char id[65] = {0};
    char name[33] = {0};
    while (pb_reader_next_field(&r, &f)) {
        if (f.wire_type == PB_WIRE_TYPE_LEN) {
            if (f.field_number == ESPB_VA_TIMER_F_ID) {
                pb_field_to_cstr(&f, id, sizeof(id));
            } else if (f.field_number == ESPB_VA_TIMER_F_NAME) {
                pb_field_to_cstr(&f, name, sizeof(name));
            }
        } else if (f.wire_type == PB_WIRE_TYPE_VARINT) {
            if (f.field_number == ESPB_VA_TIMER_F_EVENT_TYPE) {
                event = (uint32_t)f.varint_value;
            } else if (f.field_number == ESPB_VA_TIMER_F_SECONDS_LEFT) {
                left = (uint32_t)f.varint_value;
            } else if (f.field_number == ESPB_VA_TIMER_F_IS_ACTIVE) {
                active = f.varint_value != 0;
            }
        }
    }
    if (s_timer_cb) {
        s_timer_cb(event, id, name, left, active);
    }
}

static void handle_announce(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    // static: runs only on the connection task, whose stack is small
    static char media_id[384];
    static char preannounce_id[384];
    bool start_conversation = false;
    media_id[0] = preannounce_id[0] = '\0';
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_VA_ANNOUNCE_F_MEDIA_ID && f.wire_type == PB_WIRE_TYPE_LEN) {
            pb_field_to_cstr(&f, media_id, sizeof(media_id));
        } else if (f.field_number == ESPB_VA_ANNOUNCE_F_PREANNOUNCE_MEDIA_ID && f.wire_type == PB_WIRE_TYPE_LEN) {
            pb_field_to_cstr(&f, preannounce_id, sizeof(preannounce_id));
        } else if (f.field_number == ESPB_VA_ANNOUNCE_F_START_CONVERSATION && f.wire_type == PB_WIRE_TYPE_VARINT) {
            start_conversation = f.varint_value != 0;
        }
    }
    LOGI(TAG, "announce: media=%s pre=%s start_conversation=%d", media_id, preannounce_id, (int)start_conversation);
    if (s_announce_cb) {
        s_announce_cb(media_id, preannounce_id, start_conversation);
    } else {
        esphome_api_send_announce_finished(false);
    }
}

bool esphome_api_send_announce_finished(bool success)
{
    int connfd = s_active_connfd;
    if (connfd < 0) {
        return false;
    }
    uint8_t buf[8];
    size_t n = 0;
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_VA_ANNOUNCE_DONE_F_SUCCESS, success);
    esphome_frame_io_t io = { .fd = connfd };
    return send_message(&io, ESPB_MSG_VOICE_ASSISTANT_ANNOUNCE_DONE, buf, n);
}

void esphome_api_set_media_player_callback(esphome_api_media_command_cb_t cb)
{
    s_media_cb = cb;
}

static void write_media_format(uint8_t *buf, size_t cap, size_t *n, uint32_t channels, uint32_t purpose, uint32_t kbps)
{
    uint8_t fmt[32];
    size_t fn = 0;
    // 48 kHz is the output rate, so the device doesn't need to resample.
    pbw_write_string_field(fmt, sizeof(fmt), &fn, ESPB_MEDIA_FMT_F_FORMAT, "mp3");
    pbw_write_varint_field(fmt, sizeof(fmt), &fn, ESPB_MEDIA_FMT_F_SAMPLE_RATE, 48000);
    pbw_write_varint_field(fmt, sizeof(fmt), &fn, ESPB_MEDIA_FMT_F_NUM_CHANNELS, channels);
    pbw_write_varint_field(fmt, sizeof(fmt), &fn, ESPB_MEDIA_FMT_F_PURPOSE, purpose);
    pbw_write_varint_field(fmt, sizeof(fmt), &fn, ESPB_MEDIA_FMT_F_BITRATE, kbps);
    pbw_write_submessage_field(buf, cap, n, ESPB_MEDIA_LIST_F_SUPPORTED_FORMATS, fmt, fn);
}

void esphome_api_set_time_callback(esphome_api_time_cb_t cb)
{
    s_time_cb = cb;
}

void esphome_api_set_alarms_callback(esphome_api_alarms_cb_t cb)
{
    s_alarms_cb = cb;
}

bool esphome_api_request_time(void)
{
    int connfd = s_active_connfd;
    if (connfd < 0 || !s_va_subscribed) {
        return false;
    }
    esphome_frame_io_t io = { .fd = connfd };
    return send_empty(&io, ESPB_MSG_GET_TIME_REQUEST);
}

static void handle_time(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_TIME_F_EPOCH && f.wire_type == PB_WIRE_TYPE_FIXED32 && s_time_cb) {
            s_time_cb((uint32_t)f.varint_value);
        }
    }
}

static void handle_execute_service(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    static char text[512]; // runs only on the connection task
    uint32_t key = 0;
    bool has_arg = false;
    text[0] = '\0'; // an empty text is omitted on the wire
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_EXECUTE_F_KEY && f.wire_type == PB_WIRE_TYPE_FIXED32) {
            key = (uint32_t)f.varint_value;
        } else if (f.field_number == ESPB_EXECUTE_F_ARGS && f.wire_type == PB_WIRE_TYPE_LEN) {
            has_arg = true;
            pb_reader_t sub;
            pb_reader_init(&sub, f.bytes_value, f.bytes_len);
            pb_field_t a;
            while (pb_reader_next_field(&sub, &a)) {
                if (a.field_number == ESPB_EXECUTE_ARG_F_STRING && a.wire_type == PB_WIRE_TYPE_LEN) {
                    pb_field_to_cstr(&a, text, sizeof(text));
                }
            }
        }
    }
    if (key == ESPB_SET_ALARMS_KEY && has_arg && s_alarms_cb) {
        s_alarms_cb(text);
    }
}

static void send_dnd_state(int connfd)
{
    uint8_t buf[16];
    size_t n = 0;
    pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_SWITCH_F_KEY, ESPB_DND_KEY);
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_SWITCH_F_STATE, s_dnd);
    esphome_frame_io_t io = { .fd = connfd };
    send_message(&io, ESPB_MSG_SWITCH_STATE, buf, n);
}

void esphome_api_set_dnd_callback(esphome_api_dnd_cb_t cb)
{
    s_dnd_cb = cb;
}

void esphome_api_set_dnd_state(bool on)
{
    s_dnd = on;
    int connfd = s_active_connfd;
    if (connfd >= 0 && s_states_subscribed) {
        send_dnd_state(connfd);
    }
}

void esphome_api_set_counters(const esphome_api_counter_t *counters, int count)
{
    s_counters = counters;
    s_counter_count = count < ESPHOME_API_MAX_COUNTERS ? count : ESPHOME_API_MAX_COUNTERS;
}

static void send_counter(int connfd, int i)
{
    esphome_frame_io_t io = { .fd = connfd };
    uint32_t value;
    do { // again if it changed meanwhile: the newest value must arrive last
        uint8_t buf[16];
        size_t n = 0;
        value = s_counter_values[i];
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_SENSOR_F_KEY, ESPB_COUNTER_KEY + i);
        pbw_write_float_field(buf, sizeof(buf), &n, ESPB_SENSOR_F_STATE, (float)value);
        if (!send_message(&io, ESPB_MSG_SENSOR_STATE, buf, n)) {
            return;
        }
    } while (value != s_counter_values[i]);
}

void esphome_api_set_counter(int index, uint32_t value)
{
    if (index < 0 || index >= s_counter_count || s_counter_values[index] == value) {
        return;
    }
    s_counter_values[index] = value;
    int connfd = s_active_connfd;
    if (connfd >= 0 && s_states_subscribed) {
        send_counter(connfd, index);
    }
}

bool esphome_api_send_button(bool twice)
{
    int connfd = s_active_connfd;
    if (connfd < 0 || !s_states_subscribed) {
        return false;
    }
    uint8_t buf[32];
    size_t n = 0;
    pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_EVENT_F_KEY, ESPB_BUTTON_KEY);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_F_TYPE, twice ? ESPB_DOUBLE_PRESS : ESPB_PRESS);
    esphome_frame_io_t io = { .fd = connfd };
    return send_message(&io, ESPB_MSG_EVENT, buf, n);
}

static void handle_switch_command(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    uint32_t key = 0;
    bool on = false; // off is omitted on the wire
    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_SWITCH_F_KEY && f.wire_type == PB_WIRE_TYPE_FIXED32) {
            key = (uint32_t)f.varint_value;
        } else if (f.field_number == ESPB_SWITCH_F_STATE && f.wire_type == PB_WIRE_TYPE_VARINT) {
            on = f.varint_value != 0;
        }
    }
    if (key == ESPB_DND_KEY && s_dnd_cb) {
        s_dnd_cb(on);
    }
}

static void handle_list_entities(esphome_frame_io_t *io)
{
    for (int i = 0; i < s_counter_count; i++) {
        uint8_t buf[128];
        size_t n = 0;
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_OBJECT_ID, s_counters[i].object_id);
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_KEY, ESPB_COUNTER_KEY + i);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_NAME, s_counters[i].name);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_ICON, s_counters[i].icon);
        pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_STATE_CLASS, ESPB_STATE_CLASS_TOTAL_INCREASING);
        pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_SENSOR_LIST_F_CATEGORY, ESPB_CATEGORY_DIAGNOSTIC);
        send_message(io, ESPB_MSG_LIST_ENTITIES_SENSOR, buf, n);
    }
    {
        uint8_t buf[96];
        size_t n = 0;
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_OBJECT_ID, "dot_button");
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_KEY, ESPB_BUTTON_KEY);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_NAME, "Punkt-Taste");
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_DEVICE_CLASS, "button");
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_TYPES, ESPB_PRESS);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_EVENT_LIST_F_TYPES, ESPB_DOUBLE_PRESS);
        send_message(io, ESPB_MSG_LIST_ENTITIES_EVENT, buf, n);
    }
    if (s_dnd_cb) {
        uint8_t buf[96];
        size_t n = 0;
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SWITCH_LIST_F_OBJECT_ID, "do_not_disturb");
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_SWITCH_LIST_F_KEY, ESPB_DND_KEY);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SWITCH_LIST_F_NAME, "Nicht stören");
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SWITCH_LIST_F_ICON, "mdi:minus-circle");
        send_message(io, ESPB_MSG_LIST_ENTITIES_SWITCH, buf, n);
    }
    if (s_alarms_cb) {
        uint8_t arg[24], buf[64];
        size_t an = 0, n = 0;
        pbw_write_string_field(arg, sizeof(arg), &an, ESPB_SERVICE_ARG_F_NAME, "alarms");
        pbw_write_varint_field(arg, sizeof(arg), &an, ESPB_SERVICE_ARG_F_TYPE, ESPB_SERVICE_ARG_TYPE_STRING);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_SERVICE_F_NAME, "set_alarms");
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_SERVICE_F_KEY, ESPB_SET_ALARMS_KEY);
        pbw_write_submessage_field(buf, sizeof(buf), &n, ESPB_SERVICE_F_ARGS, arg, an);
        send_message(io, ESPB_MSG_LIST_ENTITIES_SERVICES, buf, n);
    }
    if (s_media_cb) {
        uint8_t buf[ESPB_TX_BUF_SIZE];
        size_t n = 0;
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_MEDIA_LIST_F_OBJECT_ID, "speaker");
        pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_MEDIA_LIST_F_KEY, ESPB_MEDIA_PLAYER_KEY);
        pbw_write_string_field(buf, sizeof(buf), &n, ESPB_MEDIA_LIST_F_NAME, "Lautsprecher");
        pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_MEDIA_LIST_F_SUPPORTS_PAUSE, true);
        write_media_format(buf, sizeof(buf), &n, 2, 0, 192);
        write_media_format(buf, sizeof(buf), &n, 1, 1, 96);
        send_message(io, ESPB_MSG_LIST_ENTITIES_MEDIA_PLAYER, buf, n);
    }
    send_empty(io, ESPB_MSG_LIST_ENTITIES_DONE_RESPONSE);
}

static void send_media_state(int connfd)
{
    uint8_t buf[32];
    size_t n = 0;
    pbw_write_fixed32_field(buf, sizeof(buf), &n, ESPB_MEDIA_STATE_F_KEY, ESPB_MEDIA_PLAYER_KEY);
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_MEDIA_STATE_F_STATE, s_media_state);
    pbw_write_float_field(buf, sizeof(buf), &n, ESPB_MEDIA_STATE_F_VOLUME, s_media_volume);
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_MEDIA_STATE_F_MUTED, s_media_muted);
    esphome_frame_io_t io = { .fd = connfd };
    send_message(&io, ESPB_MSG_MEDIA_PLAYER_STATE, buf, n);
}

void esphome_api_set_media_player_state(uint32_t state, float volume, bool muted)
{
    s_media_state = state;
    s_media_volume = volume;
    s_media_muted = muted;
    int connfd = s_active_connfd;
    if (connfd >= 0 && s_states_subscribed) {
        send_media_state(connfd);
    }
}

static void handle_media_command(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    static char url[1024]; // runs only on the connection task
    esphome_api_media_command_t cmd = {0}; // command 0 (PLAY) is omitted on the wire
    uint32_t key = 0;
    while (pb_reader_next_field(&r, &f)) {
        if (f.wire_type == PB_WIRE_TYPE_VARINT) {
            if (f.field_number == ESPB_MEDIA_CMD_F_HAS_COMMAND) {
                cmd.has_command = f.varint_value != 0;
            } else if (f.field_number == ESPB_MEDIA_CMD_F_COMMAND) {
                cmd.command = (uint32_t)f.varint_value;
            } else if (f.field_number == ESPB_MEDIA_CMD_F_HAS_VOLUME) {
                cmd.has_volume = f.varint_value != 0;
            } else if (f.field_number == ESPB_MEDIA_CMD_F_ANNOUNCEMENT) {
                cmd.announcement = f.varint_value != 0;
            }
        } else if (f.wire_type == PB_WIRE_TYPE_FIXED32 && f.field_number == ESPB_MEDIA_CMD_F_KEY) {
            key = (uint32_t)f.varint_value;
        } else if (f.wire_type == PB_WIRE_TYPE_FIXED32 && f.field_number == ESPB_MEDIA_CMD_F_VOLUME) {
            cmd.volume = pb_field_to_float(&f);
        } else if (f.wire_type == PB_WIRE_TYPE_LEN && f.field_number == ESPB_MEDIA_CMD_F_MEDIA_URL && f.bytes_len > 0) {
            if (f.bytes_len >= sizeof(url)) {
                LOGE(TAG, "media url too long (%u bytes)", (unsigned)f.bytes_len);
                return;
            }
            pb_field_to_cstr(&f, url, sizeof(url));
            cmd.media_url = url;
        }
    }
    if (key != ESPB_MEDIA_PLAYER_KEY) {
        LOGW(TAG, "media command for unknown key 0x%x", (unsigned)key);
        return;
    }
    LOGI(TAG, "media command: cmd=%d vol=%d url=%s announce=%d", cmd.has_command ? (int)cmd.command : -1,
         cmd.has_volume ? (int)(cmd.volume * 100.0f + 0.5f) : -1, cmd.media_url ? cmd.media_url : "", (int)cmd.announcement);
    if (s_media_cb) {
        s_media_cb(&cmd);
    }
}

static esphome_api_va_event_cb_t s_va_event_cb = NULL;

void esphome_api_set_voice_assistant_event_callback(esphome_api_va_event_cb_t cb)
{
    s_va_event_cb = cb;
}

// Logs event_type and any name/value data pairs (so pipeline failures are
// visible instead of silent), and forwards each one to the registered app
// callback so the app can react (stop audio streaming, play back a TTS URL,
// eventually drive the LED show). See TODO.md.
static void handle_voice_assistant_event(const uint8_t *payload, size_t len)
{
    pb_reader_t r;
    pb_reader_init(&r, payload, len);
    pb_field_t f;
    // proto3 elides a field encoding its default value, and 0 (VOICE_ASSISTANT_ERROR)
    // is event_type's default -- so an absent field here means ERROR, not "unknown".
    uint32_t event_type = ESPB_VA_EVENT_ERROR;
    char data_buf[192] = {0};
    size_t data_used = 0;
    bool had_data = false;

    while (pb_reader_next_field(&r, &f)) {
        if (f.field_number == ESPB_VA_EVT_F_EVENT_TYPE && f.wire_type == PB_WIRE_TYPE_VARINT) {
            event_type = (uint32_t)f.varint_value;
        } else if (f.field_number == ESPB_VA_EVT_F_DATA && f.wire_type == PB_WIRE_TYPE_LEN) {
            pb_reader_t sub;
            pb_reader_init(&sub, f.bytes_value, f.bytes_len);
            pb_field_t sf;
            char name[32] = {0};
            char value[256] = {0};
            while (pb_reader_next_field(&sub, &sf)) {
                if (sf.field_number == ESPB_VA_EVT_DATA_F_NAME && sf.wire_type == PB_WIRE_TYPE_LEN) {
                    pb_field_to_cstr(&sf, name, sizeof(name));
                } else if (sf.field_number == ESPB_VA_EVT_DATA_F_VALUE && sf.wire_type == PB_WIRE_TYPE_LEN) {
                    pb_field_to_cstr(&sf, value, sizeof(value));
                }
            }
            had_data = true;
            if (data_used < sizeof(data_buf)) {
                int written = snprintf(data_buf + data_used, sizeof(data_buf) - data_used,
                                        "%s%s=%s", data_used ? "," : "", name, value);
                if (written > 0) {
                    data_used += (size_t)written;
                }
            }
            if (s_va_event_cb) {
                s_va_event_cb(event_type, name, value);
            }
        }
    }
    if (!had_data && s_va_event_cb) {
        s_va_event_cb(event_type, "", "");
    }
    LOGI(TAG, "VoiceAssistantEventResponse: event_type=%u data={%s}", (unsigned)event_type, data_buf);
}

static void handle_device_info(esphome_frame_io_t *io)
{
    uint8_t buf[ESPB_TX_BUF_SIZE];
    size_t n = 0;
    pbw_write_bool_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_USES_PASSWORD, false);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_NAME, s_device_info.name);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_MAC_ADDRESS, s_device_info.mac_address);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_ESPHOME_VERSION, s_device_info.version);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_MODEL, s_device_info.model);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_MANUFACTURER, s_device_info.manufacturer);
    pbw_write_string_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_FRIENDLY_NAME, s_device_info.friendly_name);
    // Phase 1: advertised so HA recognizes this as a voice satellite once we
    // add the actual VoiceAssistantRequest/Event flow; no behavior yet.
    uint32_t va_flags = ESPB_VA_FEATURE_VOICE_ASSISTANT | ESPB_VA_FEATURE_SPEAKER |
                         ESPB_VA_FEATURE_API_AUDIO | ESPB_VA_FEATURE_ANNOUNCE |
                         ESPB_VA_FEATURE_START_CONVERSATION | (s_timer_cb ? ESPB_VA_FEATURE_TIMERS : 0);
    pbw_write_varint_field(buf, sizeof(buf), &n, ESPB_DEVINFO_F_VOICE_ASSISTANT_FEAT_FLAGS, va_flags);
    send_message(io, ESPB_MSG_DEVICE_INFO_RESPONSE, buf, n);
}

// The connection is gone: a waiting send_voice_assistant_start() must see an
// error, not the previous response's values.
static void fail_pending_response(void)
{
    if (s_va_response_pending) {
        s_va_response_error = true;
        s_va_response_pending = false;
        aos_sem_signal(&s_va_response_sem);
    }
}

// Runs one accepted connection to completion (until the peer disconnects or
// a protocol/socket error occurs). Never returns early leaving the fd open.
static void handle_connection(int connfd)
{
    esphome_frame_io_t io = { .fd = connfd };
    static uint8_t rx_buf[ESPB_RX_BUF_SIZE];

    LOGI(TAG, "client connected");
    esphome_frame_set_open_fd(connfd);
    s_states_subscribed = false;
    s_active_connfd = connfd;

    while (1) {
        uint32_t msg_type;
        size_t payload_len;
        int rc = esphome_frame_read(&io, &msg_type, rx_buf, sizeof(rx_buf), &payload_len);
        if (rc == -1) {
            LOGI(TAG, "connection closed (errno=%d)", errno);
            break;
        }
        if (rc == -2) {
            LOGW(TAG, "malformed/oversized frame, closing connection");
            break;
        }

        switch (msg_type) {
        case ESPB_MSG_HELLO_REQUEST:
            handle_hello(&io, rx_buf, payload_len);
            break;
        case ESPB_MSG_CONNECT_REQUEST:
            handle_connect(&io);
            break;
        case ESPB_MSG_DEVICE_INFO_REQUEST:
            handle_device_info(&io);
            break;
        case ESPB_MSG_SUBSCRIBE_VOICE_ASSISTANT_REQ:
            handle_subscribe_voice_assistant(&io, rx_buf, payload_len);
            break;
        case ESPB_MSG_VOICE_ASSISTANT_TIMER_EVENT:
            handle_timer_event(rx_buf, payload_len);
            break;
        case ESPB_MSG_VOICE_ASSISTANT_ANNOUNCE_REQ:
            handle_announce(rx_buf, payload_len);
            break;
        case ESPB_MSG_VOICE_ASSISTANT_AUDIO:
            // HA also pushes the reply as raw audio; we play the URL instead.
            break;
        case ESPB_MSG_VOICE_ASSISTANT_CONFIG_REQUEST:
            handle_voice_assistant_config(&io);
            break;
        case ESPB_MSG_VOICE_ASSISTANT_RESPONSE:
            handle_voice_assistant_response(rx_buf, payload_len);
            break;
        case ESPB_MSG_VOICE_ASSISTANT_EVENT_RESPONSE:
            handle_voice_assistant_event(rx_buf, payload_len);
            break;
        case ESPB_MSG_LIST_ENTITIES_REQUEST:
            // MQTT still owns restart/LED/volume, only the speaker is native.
            handle_list_entities(&io);
            break;
        case ESPB_MSG_SUBSCRIBE_STATES_REQUEST:
            s_states_subscribed = true;
            for (int i = 0; i < s_counter_count; i++) {
                send_counter(connfd, i);
            }
            if (s_dnd_cb) {
                send_dnd_state(connfd);
            }
            if (s_media_cb) {
                send_media_state(connfd);
            }
            break;
        case ESPB_MSG_SWITCH_COMMAND:
            handle_switch_command(rx_buf, payload_len);
            break;
        case ESPB_MSG_GET_TIME_RESPONSE:
            handle_time(rx_buf, payload_len);
            break;
        case ESPB_MSG_EXECUTE_SERVICE:
            handle_execute_service(rx_buf, payload_len);
            break;
        case ESPB_MSG_MEDIA_PLAYER_COMMAND:
            handle_media_command(rx_buf, payload_len);
            break;
        case ESPB_MSG_PING_REQUEST:
            send_empty(&io, ESPB_MSG_PING_RESPONSE);
            break;
        case ESPB_MSG_DISCONNECT_REQUEST:
            send_empty(&io, ESPB_MSG_DISCONNECT_RESPONSE);
            LOGI(TAG, "client requested disconnect");
            set_subscribed(false, 0);
            s_active_connfd = -1;
            fail_pending_response();
            esphome_frame_set_open_fd(-1);
            lwip_close(connfd);
            return;
        default:
            LOGD(TAG, "unhandled msg_type %u (%u bytes), ignoring", (unsigned)msg_type, (unsigned)payload_len);
            break;
        }
    }

    // Also reached on an abrupt close (rc == -1/-2 above) -- a client that
    // drops the TCP connection without a DisconnectRequest must not leave a
    // stale subscription (or a sender blocked on a response that will never
    // arrive) behind for/after the next connection.
    set_subscribed(false, 0);
    s_active_connfd = -1;
    fail_pending_response();
    esphome_frame_set_open_fd(-1);
    lwip_close(connfd);
}

static void esphome_server_task(void *arg)
{
    (void)arg;

    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        LOGE(TAG, "socket() failed");
        return;
    }

    const int enable = 1;
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(ESPB_PORT);

    if (bind(sockfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOGE(TAG, "bind() failed, errno=%d", errno);
        lwip_close(sockfd);
        return;
    }

    if (listen(sockfd, 1) < 0) {
        LOGE(TAG, "listen() failed, errno=%d", errno);
        lwip_close(sockfd);
        return;
    }

    LOGI(TAG, "listening on port %d", ESPB_PORT);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int connfd = accept(sockfd, (struct sockaddr *)&client_addr, &client_len);
        if (connfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            LOGW(TAG, "accept() failed, errno=%d", errno);
            // A persistent (non-EINTR) accept() error would otherwise retry
            // in a tight loop with no blocking syscall in between -- a
            // busy-loop at AOS_DEFAULT_APP_PRI that could starve other
            // tasks at the same priority. Found while debugging the
            // 2026-09-26 hang (not confirmed as the cause, but a real bug
            // regardless).
            aos_msleep(200);
            continue;
        }
        // HA pings every 20 s. Without a timeout a peer that vanished (power
        // cut, WiFi drop) would block the only connection slot forever.
        struct timeval tv = { .tv_sec = 90 };
        setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        tv.tv_sec = 10;
        setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        const int nodelay = 1;
        setsockopt(connfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        // One connection at a time, same as the Wyoming satellite server --
        // HA only ever opens one API connection per device anyway.
        handle_connection(connfd);
    }
}

void esphome_api_start(void)
{
    esphome_frame_init();
    aos_task_t task_handle;
    aos_task_new_ext(&task_handle, "esphome_api", esphome_server_task, NULL, 4096, AOS_DEFAULT_APP_PRI);
}
