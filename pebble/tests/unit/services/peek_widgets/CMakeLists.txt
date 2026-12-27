# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

pebble_unit_test(test_peek_widgets
  SOURCES
    kernel/timezone.c
    pebble/apps/common/services/clock/time.c
    pebble/apps/common/services/peek_widgets/peek_widgets.c
    pebble/apps/common/services/timeline/attribute.c
    pebble/apps/common/services/timeline/attribute_group.c
    pebble/apps/common/services/timeline/attributes_actions.c
    pebble/apps/common/services/timeline/item.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  PLATFORMS emery gabbro
  DEFINES CONFIG_SERVICE_PEEK_WIDGETS=1 CONFIG_SERVICE_AUDIO_COMPANION=1
)
