# SPDX-License-Identifier: Apache-2.0

"""A gallery of the audio companion's screens, for people to look at.

Needs CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL, whose ``pebble audio_ui`` puts
each screen up with made-up content and no phone, and
CONFIG_SHELL_RX_BUFF_SIZE=255, since the longer commands overflow the default
buffer. Every step saves the screen to ``$AUDIO_UI_GALLERY``, or to the test's
results. The watch's clock is held still, so two runs of the same firmware save
the same images. On a round display, what the glass does not show is painted
over in gray.
"""

import os
import sys
import time
from pathlib import Path

import pytest
from pebble_harness import notifications
from pebble_harness.ui import Button, Swipe

sys.path.append(str(Path(__file__).parents[3] / "tools" / "pbl_commands"))

NOW = 1767261600  # 2026-01-01T10:00:00Z
LATER = 1900000000  # Long after any phone connected
SETTINGS = "07e0d9cb-8957-4bf7-9d42-35bf47caadfe"
MUSE_ID = -140
# PreferredContentSize
SMALLEST, DEFAULT, LARGEST = 0, 2, 3


class Gallery:
    def __init__(self, dut, ui, build, folder):
        self.dut = dut
        self.ui = ui
        self.folder = folder
        self.prefix = ""
        self.round = bool(build.config.get("CONFIG_PLATFORM_ROUND"))
        os.makedirs(folder, exist_ok=True)

    def hold_clock(self):
        self.ui.set_time(NOW)

    def command(self, text):
        self.hold_clock()
        return self.dut.prompt("pebble " + text)

    def audio(self, text):
        return self.command("audio_ui " + text)

    def view(self, name):
        """The assistant's screen, on this view."""
        self.audio("view " + name)
        time.sleep(0.8)

    def muse(self, name):
        self.audio("view " + name)
        self.command(f"app launch {MUSE_ID}")
        time.sleep(0.8)

    def save(self, name, idle=True, delay=1.2):
        """The screen once it stops changing, or ``delay`` later if it never does."""
        self.hold_clock()
        if idle:
            image = self.ui.wait_idle(timeout=20)
        else:
            time.sleep(delay)
            image = self.ui.screenshot()
        if self.round:
            image = self._as_seen(image)
        image.save(os.path.join(self.folder, self.prefix + name + ".png"))

    @staticmethod
    def _as_seen(image):
        from PIL import Image, ImageDraw

        scale = 4
        mask = Image.new("L", (image.width * scale, image.height * scale), 0)
        glass = (0, 0, mask.width - 1, mask.height - 1)
        ImageDraw.Draw(mask).ellipse(glass, fill=255)
        mask = mask.resize(image.size, Image.LANCZOS)
        around = Image.new("RGB", image.size, (128, 128, 128))
        return Image.composite(image, around, mask)

    def is_up(self, window):
        return window in self.ui.modal_stack() + self.ui.window_stack()

    def save_dialog(self, name, window, idle=True, pages=3):
        """A dialog, and its further pages if it is one that scrolls."""
        self.save(name, idle)
        for page in range(1, pages + 1):
            self.ui.press(Button.DOWN)
            time.sleep(0.8)
            if not self.is_up(window):
                return
            self.save(f"{name}_down{page}", idle)
        self.dismiss()

    def tap(self, x, y):
        """Through the firmware, since the native build's harness cannot tap."""
        from pebble_harness.remote_input import RemoteInputTouch

        self.ui._remote_input(RemoteInputTouch(x1=x, y1=y, x2=x, y2=y, duration_ms=50))
        time.sleep(0.8)

    def dismiss(self):
        self.ui.press(Button.BACK)
        time.sleep(0.8)

    def open_settings(self, row):
        """The settings page ``row`` rows down the main list."""
        self.ui.launch_app(SETTINGS)
        time.sleep(0.8)
        self.ui.press(Button.DOWN, presses=row)
        self.ui.press(Button.SELECT)
        time.sleep(0.6)


@pytest.fixture
def gallery(dut, ui, build, test_results_dir):
    if not build.config.get("CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL"):
        pytest.skip("needs CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL")
    folder = os.environ.get("AUDIO_UI_GALLERY") or str(test_results_dir)
    ui.go_home()
    yield Gallery(dut, ui, build, folder)
    ui.go_home()


# Name: (command, the dialog's window)
PROMPTS = {
    "consent": ('consent "Pebble Audio"', None),
    "consent_long": ('consent "Dana Whitfield\'s iPhone 17 Pro"', None),
    "enable": ("enable", None),
    "pair": ("pair", None),
    "pair_waiting": ("pair_status 0", "Muse"),
    "pair_connected": ("pair_status 1", "Muse"),
    "pair_done": ("pair_status 2 1", "Muse"),
    "pair_failed": ("pair_status 2 3", "Muse"),
    "pair_timed_out": ("pair_status 2 4", "Muse"),
    "timer": ("timer", "Muse Timer"),
    "timer_label": ('timer "Take the sourdough out of the oven"', "Muse Timer"),
    "timer_short_label": ('timer "Tea"', "Muse Timer"),
    "notice": ('notice "Alarm set for 7:30 AM"', "Muse Notice"),
    "notice_long": (
        'notice "Your phone is almost full. Recordings stay on the watch until '
        'there is room."',
        "Muse Notice",
    ),
}
# These close themselves after four seconds.
ENDINGS = ("pair_done", "pair_failed", "pair_timed_out")
MARKS = ("saved", "idle", "noreceiver", "full", "failed")


def _save_prompt(gallery, name):
    command, window = PROMPTS[name]
    if name in ENDINGS:
        for _ in range(4):
            gallery.audio(command)
            gallery.save("prompt_" + name, idle=False, delay=2.5)
            if gallery.is_up(window):
                gallery.dismiss()
                return
        pytest.fail(f"{name} closed before it could be saved")
    gallery.audio(command)
    time.sleep(0.5)
    # The alarm clock never stops ringing.
    idle = not name.startswith("timer")
    if window:
        gallery.save_dialog("prompt_" + name, window, idle)
    else:
        gallery.save("prompt_" + name, idle)
        gallery.dismiss()


def _save_mark(gallery, name):
    gallery.audio(f"mark {MARKS.index(name)}")
    # A success closes itself after 1.8 seconds.
    if name in ("saved", "idle"):
        gallery.save("mark_" + name, idle=False, delay=0.8)
    else:
        time.sleep(0.5)
        gallery.save_dialog("mark_" + name, "MarkMoment")
    gallery.ui.go_home()


def test_prompts(gallery):
    for name in PROMPTS:
        _save_prompt(gallery, name)


def test_mark_moment(gallery):
    for name in MARKS:
        _save_mark(gallery, name)


def test_choose(gallery):
    gallery.audio('choose "Which alarm?" "11:48 AM" "11:08 AM" "11:18 AM" "11:58 AM"')
    gallery.save("choose_short_1")
    gallery.ui.press(Button.DOWN)
    gallery.save("choose_short_2")
    gallery.ui.press(Button.DOWN, presses=2)
    gallery.save("choose_short_4")
    gallery.dismiss()
    gallery.audio(
        'choose "Which reminder should I move?" "Call Sam about the lease" '
        '"Oliver pickup"'
    )
    gallery.save("choose_long_1")
    gallery.ui.press(Button.DOWN)
    gallery.save("choose_long_2")
    gallery.dismiss()
    gallery.audio(
        'choose "Which of these should I keep on Saturday?" '
        '"Picnic by the lake with Dana and Sam" "Dentist"'
    )
    gallery.save("choose_wrapped_1")
    gallery.ui.press(Button.DOWN)
    gallery.save("choose_wrapped_2")
    gallery.dismiss()
    gallery.audio('choose longest "Lunch with Dana" "Dinner with Sam" "Neither"')
    gallery.save("choose_longest_1")
    gallery.ui.press(Button.DOWN)
    gallery.save("choose_longest_2")
    gallery.dismiss()


def test_muse_status(gallery):
    for name in ("listening", "sending", "thinking", "searching"):
        gallery.muse(name)
        gallery.save("muse_" + name, idle=False)
        gallery.ui.go_home()
    for name in (
        "ask",
        "working",
        "setup",
        "unreachable",
        "noanswer",
        "nocatch",
        "busy",
        "nophone",
    ):
        gallery.muse(name)
        gallery.save("muse_" + name)
        gallery.ui.go_home()
    gallery.audio("view")


def test_muse_answers(gallery):
    for name, pages in (("short", 1), ("message", 0), ("options", 2), ("long", 6)):
        gallery.muse(name)
        gallery.save("muse_" + name)
        for page in range(1, pages + 1):
            gallery.ui.press(Button.DOWN)
            gallery.save(f"muse_{name}_down{page}")
        gallery.ui.go_home()
    gallery.audio("view")


def test_muse_long_answer(gallery):
    """Every page of a long answer with options, down and back up."""
    gallery.muse("essay")
    gallery.save("muse_essay")
    for page in range(1, 13):
        gallery.ui.press(Button.DOWN)
        gallery.save(f"muse_essay_down{page:02}")
    gallery.ui.press(Button.UP)
    gallery.save("muse_essay_end_up1")
    gallery.ui.press(Button.SELECT)
    gallery.save("muse_essay_menu")
    gallery.dismiss()
    gallery.save("muse_essay_menu_closed")
    gallery.ui.go_home()
    gallery.audio("view")


def test_muse_answer_arrives_while_scrolled(gallery):
    gallery.muse("essay_start")
    gallery.save("muse_arriving_1_top")
    gallery.ui.press(Button.DOWN)
    gallery.save("muse_arriving_2_scrolled")
    gallery.view("essay_more")
    gallery.save("muse_arriving_3_more")
    gallery.view("essay")
    gallery.save("muse_arriving_4_done")
    gallery.ui.press(Button.DOWN)
    gallery.save("muse_arriving_5_down")
    # More of it lands while the page is still turning.
    gallery.ui.go_home()
    gallery.muse("essay_start")
    gallery.ui.press(Button.DOWN, settle=False)
    gallery.view("essay_more")
    gallery.save("muse_arriving_6_mid_turn")
    gallery.ui.go_home()
    gallery.audio("view")


def test_muse_follow_up(gallery):
    gallery.muse("short")
    gallery.view("thinking 2")
    gallery.save("muse_followup_thinking", idle=False)
    gallery.view("followup")
    gallery.save("muse_followup")
    gallery.ui.press(Button.UP)
    gallery.save("muse_followup_up")
    gallery.view("working 3")
    gallery.save("muse_followup_working")
    gallery.view("essay 4")
    gallery.save("muse_followup_long")
    for page in range(1, 4):
        gallery.ui.press(Button.UP)
        gallery.save(f"muse_followup_long_up{page}")
    gallery.ui.go_home()
    gallery.audio("view")


def test_settings(gallery):
    ui = gallery.ui
    ui.launch_app(SETTINGS)
    time.sleep(0.8)
    gallery.save("settings_1")
    ui.press(Button.DOWN)
    gallery.save("settings_2")
    ui.press(Button.SELECT)
    gallery.save("settings_audio_1")
    for row in range(2, 6):
        ui.press(Button.DOWN)
        gallery.save(f"settings_audio_{row}")
    ui.press(Button.UP, presses=2)
    ui.press(Button.SELECT)
    gallery.save("settings_audio_restarts")
    ui.press(Button.DOWN)
    gallery.save("settings_audio_restarts_down1")
    gallery.dismiss()
    ui.press(Button.UP)
    ui.press(Button.SELECT)
    gallery.save("settings_audio_diagnostics")
    for page in range(1, 4):
        ui.press(Button.DOWN)
        gallery.save(f"settings_audio_diagnostics_down{page}")


def test_notification_settings(gallery):
    ui = gallery.ui
    gallery.open_settings(2)
    gallery.save("settings_notif_1")
    for row in range(2, 9):
        ui.press(Button.DOWN)
        gallery.save(f"settings_notif_{row}")
    ui.press(Button.UP, presses=6)
    ui.press(Button.SELECT)
    gallery.save("settings_notif_showas")


def test_quick_view_settings(gallery):
    ui = gallery.ui
    ui.launch_app(SETTINGS)
    time.sleep(0.8)
    ui.press(Button.DOWN, presses=6)
    gallery.save("settings_7")
    ui.press(Button.SELECT)
    for row in range(1, 5):
        gallery.save(f"settings_quickview_{row}")
        ui.press(Button.DOWN)
    ui.press(Button.SELECT)
    gallery.save("settings_quickview_menu")


def test_notifications(gallery):
    dut = gallery.dut
    notifications.clear(dut)
    gallery.audio("notify options")
    gallery.save("notif_muse")
    gallery.ui.press(Button.DOWN)
    gallery.save("notif_muse_down")
    gallery.dismiss()
    notifications.clear(dut)


def _play(dut, ui, title, artist, position_s, length_s=240):
    from feeds.music import Player

    # What a phone says just after it connects may be stale, so the peek waits for
    # playback to start later than that.
    _stop(dut)
    ui.set_time(LATER)
    playlist = [(title, artist, "Album", length_s)]
    player = Player(playlist, "Player", 60, True, position_s * 1000)
    for packet in player.all_packets():
        # At a hundredth of the speed, so the bar stays where it was put. Stopped, it
        # would not count as playing.
        if hasattr(packet.data, "play_rate"):
            packet.data.play_rate = 1
        dut.protocol.send_packet(packet)


def _stop(dut):
    from feeds.music import Player

    player = Player([("", "", "", 0)], "Player", 60, False, 0)
    for packet in player.all_packets():
        dut.protocol.send_packet(packet)


def test_music_peek(gallery):
    northern = ("Northern Lights", "The Fjords")
    tracks = {
        "start": (*northern, 10),
        "half": (*northern, 120),
        "end": (*northern, 236),
        "long": (
            "The Long Way Home From The Harbor",
            "Dana and the Tuesday Orchestra",
            200,
        ),
    }
    for name, (title, artist, position) in tracks.items():
        gallery.hold_clock()
        _play(gallery.dut, gallery.ui, title, artist, position)
        gallery.save("peek_music_" + name, idle=False, delay=4)
    _stop(gallery.dut)


def test_calendar_peek(gallery):
    from feeds import BlobDb, Watch
    from feeds.calendar import event_key, event_pin

    watch = Watch(gallery.dut.protocol)
    gallery.hold_clock()
    event = {
        "start": 5,
        "minutes": 60,
        "title": "Lunch with Sam",
        "location": "The boathouse",
    }
    pin = event_pin(event, NOW)
    watch.blobdb_insert(BlobDb.PINS, event_key(event["title"]), pin)
    gallery.save("peek_calendar", idle=False, delay=4)
    watch.blobdb_clear(BlobDb.PINS)


def test_notification_peek(gallery):
    ui = gallery.ui

    def show_as(button):
        gallery.open_settings(2)
        ui.press(Button.DOWN)
        ui.press(Button.SELECT)
        time.sleep(0.6)
        ui.press(button)
        ui.press(Button.SELECT)
        time.sleep(0.6)
        ui.go_home()

    notifications.clear(gallery.dut)
    show_as(Button.DOWN)
    gallery.hold_clock()
    body = "Running 10 minutes late, start without me"
    notifications.send(gallery.dut, body, sender="Oliver", timestamp=NOW)
    gallery.save("peek_notification", idle=False, delay=4)
    show_as(Button.UP)
    notifications.clear(gallery.dut)


def test_text_sizes(gallery):
    """What follows the text size setting, at both ends of it."""
    ui = gallery.ui
    try:
        for size, name in ((SMALLEST, "smallest_"), (LARGEST, "largest_")):
            gallery.audio(f"text_size {size}")
            time.sleep(0.8)
            gallery.prefix = name
            for prompt in (
                "consent_long",
                "pair_waiting",
                "pair_done",
                "timer_label",
                "notice",
                "notice_long",
            ):
                _save_prompt(gallery, prompt)
            for mark in ("saved", "idle", "full"):
                _save_mark(gallery, mark)
            gallery.audio('choose "Which alarm?" "11:48 AM" "11:08 AM" "11:18 AM"')
            gallery.save("choose")
            gallery.dismiss()
            gallery.audio('choose longest "Lunch with Dana" "Dinner with Sam"')
            gallery.save("choose_longest")
            gallery.dismiss()
            gallery.muse("options")
            gallery.save("muse_options")
            gallery.ui.go_home()
            gallery.open_settings(1)
            gallery.save("settings_audio_1")
            ui.press(Button.DOWN)
            ui.press(Button.SELECT)
            gallery.save("settings_audio_diagnostics")
            for page in range(1, 3):
                ui.press(Button.DOWN)
                gallery.save(f"settings_audio_diagnostics_down{page}")
            ui.go_home()
            gallery.hold_clock()
            _play(gallery.dut, gallery.ui, "Northern Lights", "The Fjords", 120)
            gallery.save("peek_music", idle=False, delay=4)
            _stop(gallery.dut)
    finally:
        gallery.prefix = ""
        gallery.audio(f"text_size {DEFAULT}")
        gallery.audio("view")


def test_touch(gallery):
    """Swipes turn an answer's pages, and a tap picks the row under the finger."""
    ui = gallery.ui
    gallery.muse("long")
    ui.swipe(Swipe.UP)
    gallery.save("touch_muse_swiped")
    ui.swipe(Swipe.DOWN)
    gallery.save("touch_muse_swiped_back")
    ui.go_home()
    gallery.audio("view")
    gallery.audio('choose "Which alarm?" "11:48 AM" "11:08 AM" "11:18 AM"')
    time.sleep(0.8)
    gallery.tap(130, 190)
    gallery.save("touch_choose_tapped")
    gallery.dismiss()
