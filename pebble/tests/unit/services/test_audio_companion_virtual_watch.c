/* SPDX-License-Identifier: Apache-2.0 */

// A watch the companion app's own tests can talk to: the real recording service, session, spool,
// protocol, and presence code, with a clock that moves only when it is told to. Two copies of it
// rehearse a person changing watches, which no test of one side alone can.
//
// Run as `test_audio_companion_virtual_watch audio_companion.serve` with VIRTUAL_WATCH set to the
// watch's number (1 to 255), it takes one command per line on stdin:
//
//   T <ms>        set the watch's own clock (UTC ms). It does not have to be right.
//   K <ms>        let this much time pass
//   L             the phone connects            X      the link drops
//   S <d> <c>     subscribe to Data, Control   I      read Info
//   W <hex>       write to Control
//   Y <0|1>       answer the prompt on the watch
//   E <0|1>       Background Audio on or off, on the watch
//   A <level>     how loud the room is; 0 is silence
//   U <0|1>       off, on the charger          P <n>  battery percent
//   M <0|1>       left lying, being worn       V      a notification shakes the watch
//   B             press a button               O <0|1> the link takes nothing, or takes data again
//   R <ms>        restart, and be off for this long
//
// and answers each with the lines it caused, then "." and its state:
//
//   D <hex>       a Data notification          C <hex>  a Control notification
//   I <hex>       the Info value               F <0|1>  Quiet Time for the phone's Focus
//   Q <name>      the consent prompt           N        the prompt to switch Background Audio on
//   . mic=<0|1> state=<n> captured=<frames> now=<ms>
//
// The service's log comes out between them; none of its lines start with a capital and a space.
//
// An encoded frame is 42 bytes and has the mode bits of a real one, which is how a receiver tells
// where the first microphone's ends. After the first byte: "VW" for the first microphone or "V2"
// for the second, the watch's number, the restarts so far, the watch's clock when it was captured
// (u64 LE, ms), then its frame count since the start (u32 LE) and padding. So whoever stored a
// frame can say which watch and which microphone heard it, and when.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pbl/bluetooth/audio_companion.h>
#include <pbl/wire/wire.h>

#include <pbl_test.h>
#include <pebble/core/input_buttons.h>
#include <pebble/services/accel_manager.h>
#include <pebble/services/audio_companion.h>
#include <pebble/services/audio_companion/presence.h>
#include <pebble/services/audio_companion_private.h>
#include <pebble/services/battery/battery_charger.h>
#include <pebble/services/battery/battery_state.h>
#include <pebble/services/notifications/do_not_disturb.h>
#include <pebble/services/vibe_pattern.h>
#include <pebble/services/voice/voice_speex.h>

// The service's own suite has every fake this needs. Its tests stay in its own binary, and the
// fakes that stand between the service and the outside are this file's.
#undef PBL_TEST
#define PBL_TEST(suite, name) [[maybe_unused]] static void unused_##suite##__##name(void)
#define pbl_bt_audio_companion_notify_data    unused_notify_data
#define pbl_bt_audio_companion_notify_control unused_notify_control
#define audio_companion_presence_requested    unused_presence_requested
#define voice_speex_encode_frame              unused_encode_frame
#define voice_speex_second_encode_frame       unused_second_encode_frame
#define do_not_disturb_set_phone_focus        unused_set_phone_focus
#define pbl_wire_subscribe                    unused_wire_subscribe
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#include "test_audio_companion.c"
#pragma GCC diagnostic pop
#undef pbl_bt_audio_companion_notify_data
#undef pbl_bt_audio_companion_notify_control
#undef audio_companion_presence_requested
#undef voice_speex_encode_frame
#undef voice_speex_second_encode_frame
#undef do_not_disturb_set_phone_focus
#undef pbl_wire_subscribe
#undef PBL_TEST
#define PBL_TEST(suite, name) PBL_TEST__DEFINE(PBL_TEST__TEST, suite, name, test_##suite##__##name)

#define FRAME_MS         (20U)
#define FRAME_BYTES      (42)
#define SECONDS_A_MINUTE (60U)

static FILE *s_out;
static uint8_t s_watch;
static uint8_t s_restarts;
static uint32_t s_captured;
static uint64_t s_now_ms; //!< The watch's clock.
static uint64_t s_up_ms;  //!< Since it started.
static uint32_t s_next_frame_ms;
static uint32_t s_room_level;
static bool s_connected;
static bool s_link_takes_data;
static bool s_worn;
static bool s_on_charger;
static uint64_t s_last_vibe_up_ms;

// ---- the outside -------------------------------------------------------------

static void prv_line(char kind, const uint8_t *data, size_t length) {
  fprintf(s_out, "%c ", kind);
  for (size_t i = 0; i < length; i++) {
    fprintf(s_out, "%02x", data[i]);
  }
  fputc('\n', s_out);
}

bool pbl_bt_audio_companion_notify_data(const uint8_t *data, size_t length) {
  if (!s_connected || !s_link_takes_data) {
    return false;
  }
  prv_line('D', data, length);
  return true;
}

bool pbl_bt_audio_companion_notify_control(const uint8_t *data, size_t length) {
  if (!s_connected || !s_link_takes_data) {
    return false;
  }
  prv_line('C', data, length);
  return true;
}

void do_not_disturb_set_phone_focus(bool enabled) {
  fprintf(s_out, "F %d\n", enabled);
}

static int prv_stamp(const char *microphone, uint32_t number, uint8_t *encoded, size_t size) {
  pbl_test_assert(size >= FRAME_BYTES);
  memset(encoded, 0, FRAME_BYTES);
  encoded[0] = 0x20;  // narrowband mode 4: 220 bits
  encoded[27] = 0x0a; // then wideband mode 2: 112 bits, 42 bytes in all
  memcpy(&encoded[1], microphone, 2);
  encoded[3] = s_watch;
  encoded[4] = s_restarts;
  memcpy(&encoded[5], &s_now_ms, sizeof(s_now_ms));
  memcpy(&encoded[13], &number, sizeof(number));
  return FRAME_BYTES;
}

int voice_speex_encode_frame(int16_t *samples, uint8_t *encoded, size_t max_encoded_size) {
  return prv_stamp("VW", s_captured++, encoded, max_encoded_size);
}

int voice_speex_second_encode_frame(int16_t *samples, uint8_t *encoded, size_t max_encoded_size) {
  return prv_stamp("V2", s_captured - 1U, encoded, max_encoded_size); // the first's went before it
}

PBL_WIRE_CHANNEL_DEFINE(button_chan);
PBL_WIRE_CHANNEL_DEFINE(battery_connection_chan);
static struct pbl_wire_subscriber *s_button_subscriber;
static struct pbl_wire_subscriber *s_power_subscriber;

void pbl_wire_subscribe(struct pbl_wire_subscriber *subscriber) {
  if (subscriber->chan == &button_chan) {
    s_button_subscriber = subscriber;
  } else if (subscriber->chan == &battery_connection_chan) {
    s_power_subscriber = subscriber;
  } else {
    unused_wire_subscribe(subscriber);
  }
}

bool battery_is_usb_connected(void) {
  return s_on_charger;
}

int accel_manager_peek(AccelData *position) {
  // A worn watch is never where it was a minute ago; one lying on a table always is.
  *position = (AccelData){.x = s_worn ? (int16_t)((s_up_ms / 1000U) % 7U * 150U) : 0, .z = -1000};
  return 0;
}

uint32_t vibes_get_time_since_last_vibe_ms(void) {
  return s_last_vibe_up_ms ? (uint32_t)(s_up_ms - s_last_vibe_up_ms) : UINT32_MAX;
}

static void prv_asked_for_consent(const char *name) {
  fprintf(s_out, "Q %s\n", name);
}

static void prv_asked_to_switch_on(void) {
  fprintf(s_out, "N\n");
}

// ---- time --------------------------------------------------------------------

static void prv_set_clocks(void) {
  s_uptime_seconds = (uint32_t)(s_up_ms / 1000U);
  s_ticks_extra_ms = (uint32_t)(s_up_ms % 1000U);
  s_rtc_time = (time_t)(s_now_ms / 1000U);
  s_rtc_ms = (uint16_t)(s_now_ms % 1000U);
}

static void prv_settle(void) {
  fake_system_task_callbacks_invoke_pending();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  prv_run_launcher_callbacks();
  fake_system_task_callbacks_invoke_pending();
#endif
}

//! The fake timers keep the time left to each, so letting time pass is taking it off all of them.
static void prv_pass(uint32_t ms) {
  const uint32_t minutes = (uint32_t)(s_up_ms / 60000U);
  const pbl_tick_t ticks = (pbl_tick_t)((uint64_t)ms * PBL_TICK_HZ / 1000U);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_fake_work_pending); i++) {
    struct pbl_delayed_work *work = s_fake_work_pending[i];
    if (work) {
      const pbl_tick_t left = (pbl_tick_t)work->timer.timeout.expires;
      work->timer.timeout.expires = left > ticks ? left - ticks : 0;
    }
  }
  s_up_ms += ms;
  s_now_ms += ms;
  prv_set_clocks();
  if ((uint32_t)(s_up_ms / 60000U) != minutes) {
    fake_wallclock_work_advance(SECONDS_A_MINUTE, 1);
    prv_settle();
  }
}

static void prv_hear_frame(void) {
  if (s_mic_channels == 1) {
    prv_feed_frame_at_level(s_room_level);
    return;
  }
  for (size_t i = 0; i < s_dual_mic_buffer_len; i++) {
    s_dual_mic_buffer[i] = (i & 2) ? -(int16_t)s_room_level : (int16_t)s_room_level;
  }
  s_mic_handler(s_dual_mic_buffer, s_dual_mic_buffer_len, s_mic_context);
}

static void prv_run_for(uint32_t ms) {
  while (ms > 0) {
    // Never past a frame, a timer or a minute, so each happens at its own time.
    uint32_t step = PBL_MIN(ms, 60000U - (uint32_t)(s_up_ms % 60000U));
    if (s_mic_running) {
      step = PBL_MIN(step, s_next_frame_ms);
    }
    const struct pbl_delayed_work *next = fake_work_get_next();
    if (next) {
      step = PBL_MIN(step, PBL_MAX(fake_work_timeout_ms(next), 1U));
    }
    prv_pass(step);
    ms -= step;

    if (s_mic_running) {
      s_next_frame_ms -= step;
      if (s_next_frame_ms == 0) {
        s_next_frame_ms = FRAME_MS;
        prv_hear_frame();
        prv_settle();
      }
    } else {
      s_next_frame_ms = FRAME_MS;
    }
    for (struct pbl_delayed_work *due = fake_work_get_next();
         due && due->timer.timeout.expires == 0; due = fake_work_get_next()) {
      fake_work_fire(due);
      prv_settle();
    }
  }
}

// ---- starting and restarting -------------------------------------------------

static void prv_start(void) {
  s_up_ms = 0;
  s_last_vibe_up_ms = 0;
  s_next_frame_ms = FRAME_MS;
  s_connected = false;
  s_link_takes_data = true;
  prv_set_clocks();
  audio_companion_test_reset();
  mic_manager_init();
  audio_companion_init();
  audio_companion_set_consent_handler(prv_asked_for_consent);
  audio_companion_set_enable_handler(prv_asked_to_switch_on);
  audio_companion_handle_prefs_loaded();
  prv_settle();
}

static void prv_drop_link(void) {
  if (s_connected) {
    audio_companion_handle_disconnect();
    prv_settle();
    s_connected = false;
  }
}

static void prv_restart(uint32_t off_ms) {
  // Nothing is said on the way down: the battery died, or it reset.
  s_connected = false;
  s_mic_running = false;
  fake_system_task_callbacks_cleanup();
  stub_new_timer_cleanup();
  fake_wallclock_work_cleanup();
  s_restarts++;
  s_now_ms += off_ms;
  prv_start();
}

// ---- commands ----------------------------------------------------------------

static size_t prv_hex(const char *text, uint8_t *out, size_t size) {
  size_t n = 0;
  unsigned int byte;
  while (n < size && sscanf(text, "%2x", &byte) == 1) {
    out[n++] = (uint8_t)byte;
    text += 2;
  }
  return n;
}

static void prv_command(const char *line) {
  const char *rest = line[0] && line[1] ? &line[2] : "";
  const uint64_t number = strtoull(rest, NULL, 10);
  uint8_t bytes[MAX_CAPTURED_NOTIFICATION_BYTES];

  switch (line[0]) {
    case 'T':
      s_now_ms = number;
      prv_set_clocks();
      break;
    case 'K':
      prv_run_for((uint32_t)number);
      break;
    case 'L':
      s_connected = true;
      break;
    case 'X':
      prv_drop_link();
      break;
    case 'S': {
      int data = 0;
      int control = 0;
      pbl_test_assert_eq(sscanf(rest, "%d %d", &data, &control), 2);
      prv_subscribe(data, control);
      break;
    }
    case 'I': {
      size_t length = sizeof(bytes);
      audio_companion_fill_info(bytes, &length);
      prv_line('I', bytes, length);
      break;
    }
    case 'W': {
      const size_t length = prv_hex(rest, bytes, sizeof(bytes));
      prv_send_control(bytes, length);
      break;
    }
    case 'Y':
      if (audio_companion_get_state() == AudioCompanionServiceStateDisabled) {
        audio_companion_handle_enable_response(number);
      } else {
        audio_companion_handle_consent_response(number);
        s_auth_eval =
            s_auth_receiver_exists ? AudioCompanionAuthEvalMatch : AudioCompanionAuthEvalNoReceiver;
      }
      break;
    case 'E':
      audio_companion_set_enabled(number);
      break;
    case 'A':
      s_room_level = (uint32_t)number;
      break;
    case 'U':
      s_on_charger = number;
      s_battery_state.is_plugged = number;
      s_battery_state.is_charging = number;
      if (s_power_subscriber) {
        s_power_subscriber->fn(nullptr, nullptr);
      }
      break;
    case 'P':
      s_battery_state.charge_percent = (uint8_t)number;
      s_battery_subscriber->fn(nullptr, s_battery_subscriber->context);
      break;
    case 'M':
      s_worn = number;
      break;
    case 'V':
      s_last_vibe_up_ms = s_up_ms;
      break;
    case 'B':
      if (s_button_subscriber) {
        s_button_subscriber->fn((void *)(uintptr_t)(BUTTON_ID_SELECT | (1u << 8)), nullptr);
      }
      break;
    case 'O':
      s_link_takes_data = number;
      break;
    case 'R':
      prv_restart((uint32_t)number);
      break;
    default:
      pbl_test_assert(false);
  }
  prv_settle();
  fprintf(s_out, ". mic=%d state=%d captured=%" PRIu32 " now=%" PRIu64 "\n", s_mic_running,
          audio_companion_get_state(), s_captured, s_now_ms);
  fflush(s_out);
}

static void prv_make_watch(uint8_t number) {
  s_watch = number;
  s_restarts = 0;
  s_captured = 0;
  s_now_ms = 1798700000000ULL;
  s_room_level = 0;
  s_worn = false;
  s_on_charger = false;
  // As out of the box: off, and belonging to no phone.
  s_pref_enabled = false;
  s_auth_receiver_exists = false;
  s_auth_eval = AudioCompanionAuthEvalNoReceiver;
  s_rand32_value = 0x10000000u * number + 7;
  s_battery_state = (BatteryChargeState){.charge_percent = 80};
  prv_start();
}

// ---- the program, and what keeps it honest -----------------------------------

PBL_TEST(audio_companion, serve) {
  const char *number = getenv("VIRTUAL_WATCH");
  if (!number) {
    return;
  }
  s_out = stdout;
  setvbuf(stdout, NULL, _IOFBF, 1 << 16);
  prv_make_watch((uint8_t)atoi(number));
  static char line[2 * MAX_CAPTURED_NOTIFICATION_BYTES + 8];
  while (fgets(line, sizeof(line), stdin)) {
    prv_command(line);
  }
  exit(0); // the suite's own checks at the end are about its tests
}

static char *s_said;
static size_t s_said_length;

static const char *prv_say(const char *command) {
  rewind(s_out);
  prv_command(command);
  fflush(s_out);
  s_said[s_said_length] = '\0';
  return s_said;
}

PBL_TEST(audio_companion, a_virtual_watch_records_only_with_consent_and_stamps_what_it_hears) {
  s_out = open_memstream(&s_said, &s_said_length);
  prv_make_watch(2);
  prv_command("E 1");
  prv_command("L");
  prv_command("S 1 1");

  uint8_t auth[64];
  size_t length = 0;
  char command[160] = "W ";
  prv_build_auth_request(auth, &length, 0x21);
  for (size_t i = 0; i < length; i++) {
    snprintf(&command[2 + 2 * i], 3, "%02x", auth[i]);
  }
  pbl_test_assert(strstr(prv_say(command), "Q Audio App\n"));
  pbl_test_assert(strstr(prv_say("K 5000"), "captured=0 "));

  prv_command("Y 1");
  prv_command("A 500");
  prv_command("T 1798700000000");
  const char *said = prv_say("K 2000");
  pbl_test_assert(strstr(said, "captured=100 "));
  pbl_test_assert(strstr(said, "now=1798700002000\n"));
  pbl_test_assert(strstr(said, "56570200")); // "VW", watch 2, never restarted

  prv_command("X");
  prv_drop_link();
  fclose(s_out);
  free(s_said);
}
