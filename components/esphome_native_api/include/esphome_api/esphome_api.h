// Copyright 2026
// SPDX-License-Identifier: Apache-2.0
//
// Phase 1: a minimal ESPHome native-API server. Handles the connection
// lifecycle (Hello/DeviceInfo/ListEntities/Ping/Disconnect) so this device
// can be added in Home Assistant as an ESPHome node and show up connected --
// no entities, no voice assistant support yet (see TODO.md, "ESPHome-Native-
// API statt Wyoming"). Plaintext only; Noise encryption is not implemented,
// so the corresponding ESPHome/HA config must leave the API key unset.

#ifndef ESPHOME_API_ESPHOME_API_H_
#define ESPHOME_API_ESPHOME_API_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *name;          // hostname-style id, e.g. "pinevoice-a1b2c3"
    const char *friendly_name; // display name, e.g. "PineVoice Kueche"
    const char *mac_address;   // "AA:BB:CC:DD:EE:FF"
    const char *model;         // "PineVoice"
    const char *manufacturer;  // "Pine64"
    const char *version;       // our firmware version string
} esphome_api_device_info_t;

// Must be called once before esphome_api_start(); the struct is copied
// in, the pointed-to strings are not (they must outlive the server, e.g.
// string literals or static buffers).
void esphome_api_set_device_info(const esphome_api_device_info_t *info);

// Spawns the API server task (TCP port 6053, one connection at a time).
void esphome_api_start(void);

// Whether the currently connected HA client (if any) has an active
// SubscribeVoiceAssistantRequest subscription, and the flags it sent
// (see ESPB_VA_SUBSCRIBE_* in esphome_proto.h). false/0 if never subscribed,
// or if the client explicitly unsubscribed, or if no client is connected.
bool esphome_api_voice_assistant_subscribed(void);
uint32_t esphome_api_voice_assistant_flags(void);

// Sends a VoiceAssistantRequest (start=true) to the currently connected HA
// client and waits up to timeout_ms for the matching VoiceAssistantResponse.
// Returns false if there is no active connection, the write failed, or no
// response arrived within timeout_ms; *out_port/*out_error are only valid
// when this returns true. Not yet wired to the wake-word path (see
// TODO.md) -- exposed for a CLI test command first.
bool esphome_api_send_voice_assistant_start(const char *conversation_id, uint32_t flags,
                                             uint32_t timeout_ms, uint32_t *out_port, bool *out_error);

// Sends one chunk of mic PCM as VoiceAssistantAudio on the currently active
// connection (no response expected). Pass end=true (data/len may be 0/NULL)
// to close the audio stream once the pipeline run is done. Returns false if
// there is no active connection, len exceeds the internal chunk buffer, or
// the write failed. Not yet called from the real wake-word path (see
// TODO.md) -- exercised via a CLI test command first.
bool esphome_api_send_voice_assistant_audio(const uint8_t *data, size_t len, bool end);

// Called once per (event_type, name, value) tuple decoded from an incoming
// VoiceAssistantEventResponse -- once with name/value both "" for an event
// that carries no data (e.g. RUN_START), once per data item otherwise (e.g.
// TTS_END typically carries one item, name="url"). Runs on the connection's
// own task, so keep it quick (set a flag / call another task), don't block.
typedef void (*esphome_api_va_event_cb_t)(uint32_t event_type, const char *name, const char *value);
void esphome_api_set_voice_assistant_event_callback(esphome_api_va_event_cb_t cb);

// Called when HA subscribes to the voice assistant (true) and when that
// subscription ends, including a dropped connection (false). Runs on the
// connection's own task, don't block.
typedef void (*esphome_api_subscription_cb_t)(bool subscribed);
void esphome_api_set_subscription_callback(esphome_api_subscription_cb_t cb);

// Called for a VoiceAssistantAnnounceRequest. The strings are only valid
// during the call; preannounce_id is "" if there is none. The app must answer
// every call with esphome_api_send_announce_finished(), HA waits for it. Runs
// on the connection's own task, don't block.
typedef void (*esphome_api_announce_cb_t)(const char *media_id, const char *preannounce_id, bool start_conversation);
void esphome_api_set_announce_callback(esphome_api_announce_cb_t cb);
bool esphome_api_send_announce_finished(bool success);

// Called for every VoiceAssistantTimerEventResponse; event is ESPB_VA_TIMER_*.
// Strings are only valid during the call. Setting it makes the device
// advertise timer support, so call it before esphome_api_start().
typedef void (*esphome_api_timer_cb_t)(uint32_t event, const char *id, const char *name,
                                       uint32_t seconds_left, bool active);
void esphome_api_set_timer_callback(esphome_api_timer_cb_t cb);

// Media player entity. Setting the callback before esphome_api_start() makes
// the device list one. media_url is NULL if the command carries none, and only
// valid during the call. Runs on the connection's own task, don't block.
typedef struct {
    bool has_command;
    uint32_t command; // ESPB_MEDIA_CMD_*
    bool has_volume;
    float volume;     // 0..1
    const char *media_url;
    bool announcement;
} esphome_api_media_command_t;
typedef void (*esphome_api_media_command_cb_t)(const esphome_api_media_command_t *cmd);
void esphome_api_set_media_player_callback(esphome_api_media_command_cb_t cb);
// Remembers the state and sends it if a client listens. state is
// ESPB_MEDIA_STATE_*.
void esphome_api_set_media_player_state(uint32_t state, float volume, bool muted);

// Asks the client for the time; the callback gets the answer (seconds since
// 1970) on the connection's own task. Returns false without a connection.
typedef void (*esphome_api_time_cb_t)(uint32_t epoch);
void esphome_api_set_time_callback(esphome_api_time_cb_t cb);
bool esphome_api_request_time(void);

// Action "set_alarms" with one text argument "alarms". Set before
// esphome_api_start(). The text is only valid during the call.
typedef void (*esphome_api_alarms_cb_t)(const char *alarms);
void esphome_api_set_alarms_callback(esphome_api_alarms_cb_t cb);

// "Do not disturb" switch entity. Set the callback before esphome_api_start();
// it runs on the connection's own task. The state is remembered and sent.
typedef void (*esphome_api_dnd_cb_t)(bool on);
void esphome_api_set_dnd_callback(esphome_api_dnd_cb_t cb);
void esphome_api_set_dnd_state(bool on);

// Counters as diagnostic sensors, starting at 0. Set the table before
// esphome_api_start(), it must outlive the server.
typedef struct {
    const char *object_id;
    const char *name;
    const char *icon;
} esphome_api_counter_t;
#define ESPHOME_API_MAX_COUNTERS 8
void esphome_api_set_counters(const esphome_api_counter_t *counters, int count);
// Sends the value if it changed and a client listens.
void esphome_api_set_counter(int index, uint32_t value);

// Reports the double press as an event entity. False without a client.
bool esphome_api_send_double_press(void);

// IPv4 address (network byte order) of the client that last subscribed to the
// voice assistant, i.e. Home Assistant. 0 if there was none since boot.
uint32_t esphome_api_get_peer_addr(void);

#endif // ESPHOME_API_ESPHOME_API_H_
