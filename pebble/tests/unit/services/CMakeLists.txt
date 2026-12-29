# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

# The timezone database the tests check against, as a C array. The
# firmware bakes the same bytes into a resource.
set(timezone_fixture ${CMAKE_CURRENT_BINARY_DIR}/timezone_fixture.auto.h)
set(timezones_olson ${PBL_BASE}/pebble/apps/normal/resources/base/tzdata/timezones_olson.txt)
add_custom_command(
  OUTPUT ${timezone_fixture}
  COMMAND ${PYTHON_EXECUTABLE} ${PBL_BASE}/pebble/tools/cmake/resources.py tzdata-header
          --input ${timezones_olson} --output ${timezone_fixture}
  DEPENDS ${timezones_olson} ${PBL_BASE}/pebble/tools/cmake/resources.py
  COMMENT "Generating timezone test fixture"
  VERBATIM
)
add_custom_target(pbl_timezone_fixture DEPENDS ${timezone_fixture})

pebble_unit_test(test_analytics_data_logging
  SOURCES
    pebble/apps/common/services/data_logging/analytics.c
)

pebble_unit_test(test_language_pack_protocol
  SOURCES pebble/apps/common/services/language_pack/protocol.c
)

pebble_unit_test(test_put_bytes
  SOURCES
    pebble/apps/common/services/put_bytes/put_bytes.c
    pebble/apps/common/services/put_bytes/put_bytes_storage.c
    tests/unit/support/fakes/fake_session.c
    pebble/tests/unit/support/fakes/fake_put_bytes_storage_mem.c
    pebble/tests/unit/support/fakes/fake_resource_storage.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    tests/unit/support/fakes/fake_spi_flash.c
  PLATFORMS emery gabbro flint
)

pebble_unit_test(test_get_bytes
  SOURCES
    pebble/apps/common/services/get_bytes/get_bytes.c
    tests/unit/support/fakes/fake_session.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  DEFINES CONFIG_SOC_POSIX
)

pebble_unit_test(test_language_pack
  MODULES resources
  SOURCES
    subsys/i18n/i18n.c
    pebble/tests/unit/support/fakes/fake_wire.c
    pebble/apps/common/services/language_pack/language_pack.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_language_pack_storage
  SOURCES
    pebble/apps/common/services/put_bytes/put_bytes_storage_file.c
    subsys/i18n/i18n.c
    pebble/tests/unit/support/fakes/fake_wire.c
    pebble/apps/common/services/language_pack/language_pack.c
    pebble/apps/common/resource/resource.c
    pebble/apps/common/resource/resource_storage.c
    pebble/apps/common/resource/resource_storage_builtin.c
    pebble/apps/common/resource/resource_storage_file.c
    pebble/apps/common/resource/resource_storage_flash.c
    subsys/fs/pfs/flash_translation.c
    subsys/fs/pfs/pfs.c
    subsys/fs/fs.c
    subsys/fs/pfs/pfs_fs.c
    tests/unit/support/fakes/fake_pfs.c
    pebble/apps/common/services/process_management/app_file.c
    drivers/flash/crc.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_spi_flash.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/tests/unit/support/fixtures/resources/builtin_resources.auto.c
    pebble/tests/unit/support/fixtures/resources/pfs_resource_table.c
)

pebble_unit_test(test_tick_timer
  SOURCES
    pebble/apps/common/services/tick_timer/service.c
  FUZZ
)

pebble_unit_test(test_cron
  MODULES time
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    subsys/cron/cron.c
)

pebble_unit_test(test_contacts
  MODULES settings timeline_item time rand
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/apps/common/services/contacts/attributes_address.c
    pebble/apps/common/services/contacts/contacts.c
    pebble/apps/common/services/blob_db/contacts_db.c
)

pebble_unit_test(test_evented_timer
  SOURCES
    pebble/apps/common/services/evented_timer/service.c
  FUZZ
)

pebble_unit_test(test_music_endpoint
  SOURCES
    tests/unit/support/fakes/fake_session.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/apps/common/services/music/endpoint.c
    pebble/apps/common/services/music/service.c
  DEFINES CONFIG_MUSIC_ALBUM_ART_RECENTS=2
)

pebble_unit_test(test_ping
  SOURCES
    pebble/apps/common/services/ping/service.c
)

pebble_unit_test(test_plugin_service
  SOURCES
    pebble/apps/common/services/plugin_service/service.c
  DEFINES UNITTEST_WITH_SYSCALL_PRIVILEGES=1
  FUZZ
)

pebble_unit_test(test_remote_input
  SOURCES
    pebble/apps/common/services/remote_input/service.c
    pebble/apps/common/core/input_buttons.c
    subsys/input/input.c
  DEFINES
    CONFIG_SERVICE_TOUCH
)

pebble_unit_test(test_imaging
  SOURCES
    tests/unit/support/fakes/fake_session.c
    pebble/apps/common/services/imaging/imaging.c
    kernel/scratch.c
  DEFINES CONFIG_SCRATCH_HEAP_SHARED
)

pebble_unit_test(test_notification_image
  SOURCES
    pebble/apps/common/services/notifications/notification_image.c
  DEFINES CONFIG_NOTIFICATION_IMAGE_RECENTS=2
)

pebble_unit_test(test_compass_cal
  SOURCES
    pebble/apps/common/services/ecompass/correction.c
)

pebble_unit_test(test_light
  SOURCES
    pebble/apps/common/services/light/service.c
    subsys/cron/cron.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  MODULES time
  DEFINES
    CONFIG_BACKLIGHT_HAS_COLOR
    CONFIG_ALS_SCREEN_COMPENSATION
    CONFIG_SERVICE_LIGHT_BACKLIGHT_ON_PERCENT=25
    CONFIG_SERVICE_LIGHT_DARK_THRESHOLD=0
    CONFIG_SERVICE_LIGHT_DARK_THRESHOLD_DELTA=0
  FUZZ
)

pebble_unit_test(test_als_screen_compensation
  SOURCES
    pebble/apps/common/services/light/als_screen_compensation_math.c
    pebble/apps/common/services/light/als_screen_compensation_region.c
  DEFINES CONFIG_ALS_SCREEN_COMPENSATION CONFIG_ALS_BITS=16
)

pebble_unit_test(test_phone_pp
  SOURCES
    tests/unit/support/fakes/fake_session.c
    pebble/apps/common/services/phone_call/util.c
    pebble/apps/common/services/phone_pp/service.c
)

pebble_unit_test(test_phone_call
  SOURCES
    pebble/apps/common/services/phone_call/service.c
)

pebble_unit_test(test_phone_call_handsfree
  SOURCES
    pebble/apps/common/services/phone_call/service.c
  DEFINES
    CONFIG_SERVICE_BLUETOOTH_HANDSFREE=1
)

pebble_unit_test(test_debounced_connection_service
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    tests/unit/support/fakes/fake_session.c
    pebble/tests/unit/support/fakes/fake_app_session.c
    pebble/apps/common/services/debounced_connection_service/service.c
    kernel/timezone.c
    pebble/apps/common/services/clock/time.c
  FUZZ
)

pebble_unit_test(test_timeline_item
  MODULES timeline_item time rand
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_clock
  MODULES resources time
  SOURCES
    subsys/i18n/i18n.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/apps/common/services/timezone_database/service.c
    pebble/apps/common/services/clock/service.c
    pebble/apps/common/applib/pbl_std/strftime.c
    pebble/apps/common/applib/pbl_std/timelocal.c
  DEFINES
    CONFIG_BACKLIGHT_HAS_COLOR
    CONFIG_SERVICE_SERVICES_NORMAL
  FUZZ
)

pebble_unit_test(test_timezone_database
  SOURCES
    tests/unit/support/fakes/fake_spi_flash.c
    pebble/apps/common/services/timezone_database/service.c
  INCLUDES ${CMAKE_CURRENT_BINARY_DIR}
  DEPENDS pbl_timezone_fixture
)

pebble_unit_test(test_wakeup
  MODULES resources settings rand
  SOURCES
    pebble/apps/common/process_management/pebble_process_info.c
    pebble/apps/common/services/wakeup/service.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  FUZZ
)

pebble_unit_test(test_migrate_wakeup
  MODULES resources settings rand
  SOURCES
    pebble/apps/common/process_management/pebble_process_info.c
    pebble/apps/common/services/wakeup/service.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_registry_endpoint
  SOURCES
    pebble/apps/common/services/registry_endpoint/service.c
)

pebble_unit_test(test_audio_endpoint
  SOURCES
    pebble/apps/common/services/audio_endpoint/service.c
    tests/unit/support/fakes/fake_session.c
)

pebble_unit_test(test_speaker_service
  SOURCES
    pebble/apps/common/services/speaker/speaker_service.c
    pebble/apps/common/services/speaker/note_sequence.c
    pebble/apps/common/services/speaker/pcm_stream.c
    pebble/apps/common/services/speaker/track_player.c
  DEFINES CONFIG_SPEAKER=1 CONFIG_SERVICE_SPEAKER_STANDBY_MS=0 CONFIG_CHARGER_HIGH_LOAD=1
)

pebble_unit_test(test_speaker_syscalls
  SOURCES
    pebble/apps/common/services/speaker/speaker_syscalls.c
  DEFINES UNITTEST_WITH_SYSCALL_PRIVILEGES=1
  FUZZ
)

pebble_unit_test(test_transcription
  SOURCES
    pebble/apps/common/services/voice/transcription.c
)

pebble_unit_test(test_speech_end
  SOURCES pebble/apps/common/services/voice/speech_end.c
  INCLUDES pebble/apps/common/services/voice third_party/libfvad/libfvad/include
)

pebble_unit_test(test_speech_end_fvad
  SOURCES pebble/apps/common/services/voice/speech_end.c
  INCLUDES pebble/apps/common/services/voice third_party/libfvad/libfvad/include
  LIBS fvad
)

pebble_unit_test(test_voice
  SOURCES
    pebble/apps/common/services/voice/transcription.c
    pebble/apps/common/services/voice/voice.c
  INCLUDES pebble/apps/common/services/voice
  DEFINES CONFIG_MIC
  FUZZ
)

pebble_unit_test(test_voice_endpoint
  MODULES rand
  SOURCES
    pebble/apps/common/services/voice/transcription.c
    pebble/apps/common/services/voice_endpoint/service.c
    tests/unit/support/fakes/fake_session.c
  DEFINES CONFIG_MIC
)

pebble_unit_test(test_app_cache
  MODULES settings
  SOURCES
    pebble/apps/common/services/process_management/app_file.c
    pebble/apps/common/services/app_cache/service.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_mic_manager
  SOURCES
    pebble/apps/common/services/mic_manager/mic_manager.c
)

pebble_unit_test(test_mic_stream
  SOURCES
    pebble/apps/common/services/mic_stream/mic_stream.c
    pebble/apps/common/services/mic_manager/mic_manager.c
)

pebble_unit_test(test_app_install_manager
  MODULES settings rand gtypes
  SOURCES
    pebble/apps/common/resource/resource.c
    pebble/apps/common/resource/resource_storage.c
    pebble/apps/common/resource/resource_storage_builtin.c
    pebble/apps/common/resource/resource_storage_file.c
    pebble/apps/common/resource/resource_storage_flash.c
    pebble/apps/common/services/process_management/app_file.c
    pebble/apps/common/services/app_cache/service.c
    pebble/apps/common/services/process_management/app_storage.c
    pebble/apps/common/process_management/app_install_manager.c
    pebble/apps/common/process_management/pebble_process_md.c
    pebble/apps/common/services/blob_db/app_db.c
    pebble/apps/common/process_management/pebble_process_info.c
    drivers/flash/crc.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/tests/unit/support/fixtures/resources/builtin_resources.auto.c
    pebble/tests/unit/support/fakes/fake_system_app_registry_apps.c
  OVERRIDES fake_app_registry
)

pebble_unit_test(test_app_menu_data_source
  MODULES settings rand gtypes
  SOURCES
    drivers/flash/crc.c
    pebble/apps/common/process_management/app_install_manager.c
    pebble/apps/common/process_management/app_menu_data_source.c
    pebble/apps/common/process_management/pebble_process_info.c
    pebble/apps/common/process_management/pebble_process_md.c
    pebble/apps/common/resource/resource.c
    pebble/apps/common/resource/resource_storage.c
    pebble/apps/common/resource/resource_storage_builtin.c
    pebble/apps/common/resource/resource_storage_file.c
    pebble/apps/common/resource/resource_storage_flash.c
    pebble/apps/common/services/app_cache/service.c
    pebble/apps/common/services/blob_db/app_db.c
    pebble/apps/common/services/process_management/app_file.c
    pebble/apps/common/services/process_management/app_order_storage.c
    pebble/apps/common/services/process_management/app_storage.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/tests/unit/support/fakes/fake_system_app_registry_apps.c
    pebble/tests/unit/support/fixtures/resources/builtin_resources.auto.c
  OVERRIDES fake_app_registry
)

pebble_unit_test(test_process_loader_storage
  SOURCES
    lib/util/build_id.c
    pebble/apps/common/process_management/pebble_process_info.c
    pebble/apps/common/process_management/pebble_process_md.c
    pebble/apps/common/services/process_management/app_storage.c
    pebble/apps/common/services/process_management/process_loader_storage.c
    pebble/apps/common/process_management/process_runtime.c
    subsys/loader/loader.c
  DEFINES
    CONFIG_LOADER_LOG_LEVEL=0
)

# A firmware of each ABI
pebble_unit_test(test_app_storage_abi
  SOURCES
    lib/util/build_id.c
    pebble/apps/common/services/process_management/app_storage.c
  DEFINES TEST_FIRMWARE_ABI=1
)

pebble_unit_test(test_app_storage_abi_rv32imc
  SOURCE test_app_storage_abi.c
  SOURCES
    lib/util/build_id.c
    pebble/apps/common/services/process_management/app_storage.c
  DEFINES CONFIG_APP_SDK_RV32IMC TEST_FIRMWARE_ABI=255
)

pebble_unit_test(test_app_fetch_endpoint
  MODULES rand
  SOURCES
    pebble/apps/common/services/app_fetch_endpoint/service.c
    tests/unit/support/fakes/fake_session.c
)

pebble_unit_test(test_accel_manager
  SOURCES
    drivers/base/device.c
    drivers/timer/timer.c
    drivers/sensor/sensor.c
    pebble/apps/common/services/accel_manager/service.c
    subsys/sensing/sensing.c
  DEFINES
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_SENSOR_LOG_LEVEL=0
    CONFIG_SENSING_LOG_LEVEL=0
    CONFIG_SENSING_SENSORS=2
    CONFIG_SENSING_BUFFER_FRAMES=200
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MIN=1000
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MAX=9000
  FUZZ
)

# The same, with the Getafix shake thresholds and LIS2DW12 codes.
pebble_unit_test(test_accel_manager_getafix
  SOURCE test_accel_manager.c
  SOURCES
    drivers/base/device.c
    drivers/timer/timer.c
    drivers/sensor/sensor.c
    pebble/apps/common/services/accel_manager/service.c
    subsys/sensing/sensing.c
  DEFINES
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_SENSOR_LOG_LEVEL=0
    CONFIG_SENSING_LOG_LEVEL=0
    CONFIG_SENSING_SENSORS=2
    CONFIG_SENSING_BUFFER_FRAMES=200
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MIN=613
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MAX=17162
    TEST_WK_THS_CODE_MAX=28
)

# The same, with the Obelix and Asterix shake thresholds and LSM6DSO codes.
pebble_unit_test(test_accel_manager_obelix
  SOURCE test_accel_manager.c
  SOURCES
    drivers/base/device.c
    drivers/timer/timer.c
    drivers/sensor/sensor.c
    pebble/apps/common/services/accel_manager/service.c
    subsys/sensing/sensing.c
  DEFINES
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_SENSOR_LOG_LEVEL=0
    CONFIG_SENSING_LOG_LEVEL=0
    CONFIG_SENSING_SENSORS=2
    CONFIG_SENSING_BUFFER_FRAMES=200
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MIN=613
    CONFIG_SERVICE_ACCEL_MANAGER_SHAKE_THRESHOLD_MAX=24517
    TEST_WK_THS_CODE_MAX=40
)

pebble_unit_test(test_app_file
  SOURCES
    pebble/apps/common/services/process_management/app_file.c
)

pebble_unit_test(test_do_not_disturb
  MODULES settings time
  SOURCES
    pebble/apps/common/services/notifications/alerts_preferences.c
    pebble/apps/common/services/notifications/do_not_disturb.c
    subsys/cron/cron.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  FUZZ
)

pebble_unit_test(test_weather_service
  MODULES settings time
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/apps/common/services/blob_db/weather_db.c
    pebble/apps/common/services/weather/weather_service.c
    pebble/tests/unit/services/blob_db/weather_data_shared.c
)

pebble_unit_test(test_vibe
  SOURCES
    pebble/apps/common/services/vibe_pattern/service.c
    pebble/apps/common/applib/ui/vibes.c
    subsys/haptics/player.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  FUZZ
)

pebble_unit_test(test_vibe_intensity
  SOURCES
    pebble/apps/common/services/vibes/vibe_intensity.c
)

pebble_unit_test(test_vibe_score
  SOURCES
    pebble/apps/common/services/vibes/vibe_score.c
)

pebble_unit_test(test_vibe_score_info
  SOURCES
    pebble/apps/common/services/vibes/vibe_score_info.c
)

pebble_unit_test(test_touch
  SOURCES
    pebble/apps/common/services/touch/touch.c
  FUZZ
)

pebble_unit_test(test_touch_session
  SOURCES
    pebble/apps/common/services/touch/touch_session.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_hrm_manager
  SOURCES
    pebble/apps/common/services/hrm/hrm_manager.c
    kernel/tick.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/tests/unit/support/fakes/fake_accel_service.c
  FUZZ
)

pebble_unit_test(test_hrm_agc
  SOURCES
    pebble/apps/common/services/hrm/hrm_agc.c
  DEFINES
    CONFIG_SERVICE_HRM_LOG_LEVEL=0
)

pebble_unit_test(test_hrm_ppg
  SOURCES
    pebble/apps/common/services/hrm/hrm_agc.c
    pebble/apps/common/services/hrm/hrm_ppg.c
    drivers/base/device.c
    drivers/sensor/sensor.c
    drivers/sensor/ppg/sim.c
  DEFINES
    CONFIG_HRM_HRV
    CONFIG_SERVICE_HRM_LOG_LEVEL=0
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_SENSOR_LOG_LEVEL=0
)

pebble_unit_test(test_hrm_backend_sim
  SOURCES
    pebble/apps/common/services/hrm/backend_sim.c
    pebble/apps/common/services/hrm/hrm_agc.c
    pebble/apps/common/services/hrm/hrm_ppg.c
    drivers/base/device.c
    drivers/sensor/sensor.c
    drivers/sensor/ppg/sim.c
  DEFINES
    CONFIG_SERVICE_HRM_LOG_LEVEL=0
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_SENSOR_LOG_LEVEL=0
)

pebble_unit_test(test_stationary
  SOURCES
    pebble/apps/common/services/stationary/service.c
  DEFINES
    CONFIG_SERVICE_STATIONARY_MODE
    CONFIG_SERVICE_STATIONARY_LOG_LEVEL=0
)

pebble_unit_test(test_ecompass
  SOURCES
    pebble/apps/common/services/ecompass/service.c
  DEFINES
    CONFIG_SERVICE_ECOMPASS_LOG_LEVEL=0
  FUZZ
)

pebble_unit_test(test_app_glance_service
  SOURCES
    pebble/apps/common/services/app_glances/app_glance_service.c
    pebble/apps/common/services/blob_db/app_glance_db.c
    pebble/apps/common/services/timeline/attribute.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/tests/unit/support/fakes/fake_settings.c
  FUZZ
)

pebble_unit_test(test_clock_time
  MODULES time
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_mic_capture
  SOURCES
    pebble/apps/common/services/mic_capture/mic_capture.c
    pebble/apps/common/services/mic_manager/mic_manager.c
    pebble/apps/common/services/blob_db/app_db.c
    pebble/tests/unit/support/fakes/fake_settings.c
  DEFINES CONFIG_SERVICE_MIC_CAPTURE
)

pebble_unit_test(test_voice_speex
  SOURCES pebble/apps/common/services/voice/voice_speex.c kernel/scratch.c
  DEFINES CONFIG_SCRATCH_HEAP_SIZE=1048576
  LIBS speex
  INCLUDES third_party/speex third_party/speex/speex/include
)

pebble_unit_test(test_voice_speex_high_rate
  SOURCE test_voice_speex.c
  SOURCES pebble/apps/common/services/voice/voice_speex.c kernel/scratch.c
  DEFINES
    CONFIG_SCRATCH_HEAP_SIZE=1048576
    CONFIG_VOICE_SPEEX_HIGH_RATE=1
    CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC=1
  LIBS speex
  INCLUDES third_party/speex third_party/speex/speex/include
)

pebble_unit_test(test_prf_update
  SOURCES
    pebble/apps/common/services/prf_update/service.c
    pebble/tests/unit/support/fakes/fake_bootbit.c
    tests/unit/support/fakes/fake_spi_flash.c
  DEFINES CONFIG_SERVICE_PRF_UPDATE_LOG_LEVEL=4
)

pebble_unit_test(test_ams
  SOURCES
    pebble/apps/common/services/music/ams_util.c
    pebble/apps/common/services/music/ams.c
    subsys/bluetooth/clients/ams/ams.c
    pebble/apps/common/services/music/service.c
    tests/unit/support/fakes/fake_gattc_service.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  INCLUDES third_party/nimble/mynewt-nimble/nimble/host/include
  DEFINES CONFIG_MUSIC_ALBUM_ART_RECENTS=0
)

pebble_unit_test(test_ams_util
  SOURCES
    pebble/apps/common/services/music/ams_util.c
)

pebble_unit_test(test_system_message
  SOURCES
    pebble/apps/common/services/system_message/service.c
)

pebble_unit_test(test_system_versions
  SOURCES
    pebble/apps/common/services/system_versions/service.c
  DEFINES
    CONFIG_SERVICE_ACTIVITY
    CONFIG_SERVICE_BLOB_DB
)

add_subdirectory(activity)
add_subdirectory(app_message)
add_subdirectory(battery)
add_subdirectory(blob_db)
add_subdirectory(bluetooth)
add_subdirectory(compositor)
add_subdirectory(health)
add_subdirectory(notifications)
add_subdirectory(peek_widgets)
add_subdirectory(protobuf_log)
add_subdirectory(timeline)

pebble_unit_test(test_put_bytes_storage_raw
  SOURCES
    drivers/flash/crc.c
    pebble/apps/common/services/put_bytes/put_bytes_storage_raw.c
    tests/unit/support/fakes/fake_spi_flash.c
)

pebble_unit_test(test_get_bytes_storage
  SOURCES
    pebble/apps/common/services/get_bytes/get_bytes_storage.c
  DEFINES
    CONFIG_COREDUMP=1
    CONFIG_FS=1
)

pebble_unit_test(test_battery_state_store
  SOURCES
    pebble/apps/common/services/battery/battery_state_store.c
    tests/unit/support/fakes/fake_spi_flash.c
)

pebble_unit_test(test_battery_state_store_settings
  SOURCE test_battery_state_store.c
  MODULES settings time
  SOURCES
    pebble/apps/common/services/battery/battery_state_store.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  DEFINES CONFIG_SETTINGS=1
)

pebble_unit_test(test_tz_storage_flash
  SOURCES
    pebble/apps/common/services/clock/tz_storage_flash.c
    tests/unit/support/fakes/fake_rtc.c
    tests/unit/support/fakes/fake_spi_flash.c
)

pebble_unit_test(test_app_order_endpoint
  SOURCES
    pebble/apps/common/services/app_order_endpoint/service.c
)

pebble_unit_test(test_health_sync_endpoint
  SOURCES
    pebble/apps/common/services/health_sync_endpoint/service.c
)

pebble_unit_test(test_app_log_endpoint
  SOURCES
    pebble/apps/common/services/app_log_endpoint/service.c
  DEFINES
    CONFIG_SERVICE_APP_LOG_ENDPOINT_PP
)

pebble_unit_test(test_log_dump_endpoint
  SOURCES
    pebble/apps/common/services/log_dump_endpoint/service.c
)

pebble_unit_test(test_poll_remote
  SOURCES
    pebble/apps/common/services/poll_remote/service.c
  DEFINES
    CONFIG_SERVICE_POLL_REMOTE_ENDPOINT
)

pebble_unit_test(test_firmware_update
  SOURCES
    pebble/apps/common/services/firmware_update/service.c
)

pebble_unit_test(test_send_text_service
  SOURCES
    pebble/apps/common/services/send_text_service/service.c
)

pebble_unit_test(test_alarm_tones
  SOURCES
    pebble/apps/common/services/alarms/alarm_tones.c
)

pebble_unit_test(test_touch_nav_service
  SOURCES
    pebble/apps/common/services/touch/touch_nav_service.c
    pebble/subsys/graphics/draw/gtypes.c
    pebble/subsys/graphics/ui/layer.c
    pebble/subsys/graphics/ui/recognizer/recognizer.c
    pebble/subsys/graphics/ui/recognizer/manager.c
    pebble/subsys/graphics/ui/recognizer/pan.c
    pebble/subsys/graphics/ui/recognizer/swipe.c
    pebble/subsys/graphics/ui/recognizer/tap.c
    pebble/subsys/graphics/ui/recognizer/touch_nav.c
    pebble/subsys/graphics/ui/recognizer/velocity.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  DEFINES CONFIG_TOUCH
  FUZZ
)

pebble_unit_test(test_mic_source
  SOURCES
    pebble/apps/common/services/mic_manager/mic_source.c
  DEFINES
    CONFIG_SERVICE_MIC_MANAGER_QUEUE_MAX_MS=320
    CONFIG_SERVICE_MIC_MANAGER_QUEUE_MIN_MS=128
)

pebble_unit_test(test_idle_watchdog
  SOURCES
    pebble/apps/common/services/idle_watchdog/service.c
  OVERRIDES nimble_ble
)

pebble_unit_test(test_rtc_sync
  SOURCES
    pebble/apps/common/services/clock/rtc_sync.c
  DEFINES CONFIG_SERVICE_CLOCK_RTC_SAVE_INTERVAL=600
)

pebble_unit_test(test_process_commands
  SOURCES
    pebble/apps/common/services/process_management/process_commands.c
    subsys/shell/shell.c
  DEFINES
    CONFIG_SHELL
    CONFIG_SHELL_ARGC_MAX=6
    CONFIG_SHELL_CMD_BUFF_SIZE=64
    CONFIG_SHELL_PRINTF_BUFF_SIZE=128
    CONFIG_SHELL_RX_BUFF_SIZE=16
)

pebble_unit_test(test_mfg_serials
  SOURCES
    pebble/apps/common/services/mfg_info/mfg_serials.c
  DEFINES CONFIG_FLASH_OTP=1
  PLATFORMS emery
)

pebble_unit_test(test_do_not_disturb_focus
  SOURCE test_do_not_disturb.c
  MODULES settings time
  SOURCES
    pebble/apps/common/services/notifications/alerts_preferences.c
    pebble/apps/common/services/notifications/do_not_disturb.c
    subsys/cron/cron.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  DEFINES CONFIG_SERVICE_AUDIO_COMPANION=1
)

pebble_unit_test(test_music_service
  SOURCES
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
    pebble/apps/common/services/music/service.c
  DEFINES CONFIG_MUSIC_ALBUM_ART_RECENTS=2
)

pebble_unit_test(test_audio_companion_protocol
  SOURCES
    pebble/apps/common/services/audio_companion/protocol.c
)

pebble_unit_test(test_audio_companion_presence
  SOURCES
    pebble/apps/common/services/audio_companion/presence.c
    pebble/apps/common/services/audio_companion/presence_platform.c
)

# The heartbeat the official Core Devices app's Battery screen is built from. See
# UPSTREAM_MERGE_CHECKLIST.md Trap 1: the schema guard checks the record's shape, this checks the
# bytes the firmware actually hands to DLS.
pebble_unit_test(test_analytics_native_heartbeat
  SOURCES
    kernel/build_id.c
    subsys/analytics/analytics.c
    pebble/apps/common/services/data_logging/analytics.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

pebble_unit_test(test_audio_companion_spool
  SOURCES
    pebble/apps/common/services/audio_companion/spool.c
)

pebble_unit_test(test_audio_companion_auth
  MODULES settings time rand
  SOURCES
    pebble/apps/common/services/audio_companion/auth.c
    third_party/mbedtls/mbedtls/library/sha256.c
    third_party/mbedtls/mbedtls/library/platform_util.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
  INCLUDES
    third_party/mbedtls/mbedtls/include
    third_party/mbedtls/mbedtls/library
    third_party/mbedtls/include
  DEFINES
    MBEDTLS_CONFIG_FILE="pbl_mbedtls_config.h"
    CONFIG_SERVICE_AUDIO_COMPANION=1
)

# The fake external RAM, which forgets everything each time it is powered on: 512 KiB, with the
# spool's region in its upper half as on the watch (eight 32 KB chunks).
set(audio_companion_extram_defines
  CONFIG_SCRATCH_HEAP_SIZE=524288
  AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET=262144
  AUDIO_COMPANION_EXTRAM_SPOOL_BYTES=262144
)

# The external RAM trial: a 4 KiB ring and a 64 KiB check block, so a test goes round the ring in
# a few hundred frames.
set(audio_companion_memory_trial_defines
  CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL=1
  AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES=4096
  AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES=65536
)

pebble_unit_test(test_audio_companion_memory_trial
  SOURCES
    pebble/apps/common/services/audio_companion/memory_trial.c
  DEFINES
    CONFIG_SERVICE_AUDIO_COMPANION=1
    ${audio_companion_extram_defines}
    ${audio_companion_memory_trial_defines}
)

# The service with the spool in the external RAM and without the memory trial, which the spool must
# not depend on.
pebble_unit_test(test_audio_companion
  SOURCES
    pebble/apps/common/services/audio_companion/audio_companion.c
    pebble/apps/common/services/mic_manager/mic_manager.c
    pebble/apps/common/services/audio_companion/protocol.c
    pebble/apps/common/services/audio_companion/reboot_trace.c
    pebble/apps/common/services/audio_companion/spool.c
  # Real watchdog API declarations, so the test can fake the SoC's reset cause.
  DEFINES
    CONFIG_WATCHDOG=1
    CONFIG_SERVICE_AUDIO_COMPANION=1
    CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL=1
    ${audio_companion_extram_defines}
)

pebble_unit_test(test_audio_companion_power
  SOURCES
    pebble/apps/common/services/audio_companion/power.c
  DEFINES
    CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS=1
    CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL=0
    CONFIG_CPU_IDLE=1
)

# Both watches record wideband, share the mic with push-to-talk, and run watch actions.
set(audio_companion_ptt_sources
  pebble/apps/common/services/audio_companion/audio_companion.c
  pebble/apps/common/services/mic_manager/mic_manager.c
  pebble/apps/common/services/audio_companion/assistant_view.c
  pebble/apps/common/services/audio_companion/memory_trial.c
  pebble/apps/common/services/audio_companion/protocol.c
  pebble/apps/common/services/audio_companion/reboot_trace.c
  pebble/apps/common/services/audio_companion/spool.c
  pebble/apps/common/services/audio_companion/watch_actions.c
)
set(audio_companion_ptt_defines
  CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS=1
  CONFIG_WATCHDOG=1
  CONFIG_SERVICE_AUDIO_COMPANION_PTT=1
  CONFIG_SERVICE_AUDIO_COMPANION=1
  CONFIG_VOICE_SPEEX_HIGH_RATE=1
  CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL=1
  ${audio_companion_extram_defines}
  ${audio_companion_memory_trial_defines}
)

pebble_unit_test(test_audio_companion_ptt
  SOURCE test_audio_companion.c
  SOURCES ${audio_companion_ptt_sources}
  DEFINES ${audio_companion_ptt_defines} CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC=1
)

# On the Round 2, recording uses one mic but a diagnostic clip can still request both.
pebble_unit_test(test_audio_companion_round
  SOURCE test_audio_companion.c
  SOURCES
    ${audio_companion_ptt_sources}
    pebble/apps/common/services/audio_companion/dual_mic_test.c
    subsys/crc/crc32.c
  DEFINES
    ${audio_companion_ptt_defines}
    CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST=1
    DUAL_MIC_TEST_EXTRAM_OFFSET=4096
)

# Exercise the diagnostic clip alongside two-channel recording at the lower bitrate.
pebble_unit_test(test_audio_companion_dual_mic
  SOURCE test_audio_companion.c
  SOURCES
    pebble/apps/common/services/audio_companion/audio_companion.c
    pebble/apps/common/services/mic_manager/mic_manager.c
    pebble/apps/common/services/audio_companion/dual_mic_test.c
    pebble/apps/common/services/audio_companion/memory_trial.c
    subsys/crc/crc32.c
    pebble/apps/common/services/audio_companion/protocol.c
    pebble/apps/common/services/audio_companion/reboot_trace.c
    pebble/apps/common/services/audio_companion/spool.c
  DEFINES
    CONFIG_WATCHDOG=1
    CONFIG_SERVICE_AUDIO_COMPANION=1
    CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL=1
    CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC=1
    CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST=1
    # Two seconds of clip from the start of the memory trial's check block, as on the watch
    DUAL_MIC_TEST_EXTRAM_OFFSET=4096
    ${audio_companion_extram_defines}
    ${audio_companion_memory_trial_defines}
)

# The same service as a program the companion app's tests talk to (see the top of the source): what
# the watch builds, an 8 MiB spool included, with the real presence code.
pebble_unit_test(test_audio_companion_virtual_watch
  SOURCES
    pebble/apps/common/services/audio_companion/audio_companion.c
    pebble/apps/common/services/mic_manager/mic_manager.c
    pebble/apps/common/services/audio_companion/assistant_view.c
    pebble/apps/common/services/audio_companion/memory_trial.c
    pebble/apps/common/services/audio_companion/presence.c
    pebble/apps/common/services/audio_companion/presence_platform.c
    pebble/apps/common/services/audio_companion/protocol.c
    pebble/apps/common/services/audio_companion/reboot_trace.c
    pebble/apps/common/services/audio_companion/spool.c
    pebble/apps/common/services/audio_companion/watch_actions.c
  DEFINES
    CONFIG_WATCHDOG=1
    CONFIG_SERVICE_AUDIO_COMPANION_PTT=1
    CONFIG_SERVICE_AUDIO_COMPANION=1
    CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL=1
    CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC=1
    CONFIG_VOICE_SPEEX_HIGH_RATE=1
    # The spool as on the watch, with its hour of room
    CONFIG_SCRATCH_HEAP_SIZE=16777216
    ${audio_companion_memory_trial_defines}
)

pebble_unit_test(test_audio_companion_assistant_view
  SOURCES
    pebble/apps/common/services/audio_companion/assistant_view.c
)

pebble_unit_test(test_audio_companion_muse
  SOURCES
    pebble/apps/common/services/audio_companion/muse_setup_relay.c
    pebble/apps/common/services/audio_companion/protocol.c
)

pebble_unit_test(test_audio_companion_reboot_trace
  SOURCES
    pebble/apps/common/services/audio_companion/reboot_trace.c
)

# Real-Speex golden bitstream test: compiles the vendored fixed-point encoder and
# decoder for the host with the same defines third_party/speex/CMakeLists.txt uses,
# so the bitstream matches the watch byte-for-byte.
set(audio_companion_speex_sources
  bits.c cb_search.c exc_10_16_table.c exc_10_32_table.c
  exc_20_32_table.c exc_5_256_table.c exc_5_64_table.c exc_8_128_table.c
  filters.c gain_table.c gain_table_lbr.c hexc_10_32_table.c
  hexc_table.c high_lsp_tables.c kiss_fft.c kiss_fftr.c lpc.c lsp.c
  lsp_tables_nb.c ltp.c modes.c modes_wb.c nb_celp.c quant_lsp.c
  smallft.c speex.c speex_callbacks.c speex_header.c
  stereo.c vbr.c vorbis_psy.c vq.c window.c
)
list(TRANSFORM audio_companion_speex_sources
     PREPEND third_party/speex/speex/libspeex/)
# sb_celp.c goes through a wrapper that silences its dead locals under clang -Werror.
list(APPEND audio_companion_speex_sources
     pebble/tests/unit/services/audio_companion_speex_sb_celp.c)

pebble_unit_test(test_audio_companion_speex
  SOURCES ${audio_companion_speex_sources}
  INCLUDES
    third_party/speex
    third_party/speex/speex/include
    third_party/speex/speex/libspeex
  DEFINES
    HAVE_CONFIG_H
    OS_SUPPORT_CUSTOM
    FIXED_POINT
    DISABLE_FLOAT_API
    DISABLE_VBR
    DISABLE_WARNINGS
    DISABLE_NOTIFICATIONS
    "NB_ENC_STACK=(2000*sizeof(spx_sig_t))"
    "NB_DEC_STACK=(1500*sizeof(spx_sig_t))"
)

pebble_unit_test(test_audio_companion_platform
  MODULES rand
  SOURCES pebble/apps/common/services/audio_companion/watch_actions_platform.c
  DEFINES CONFIG_SERVICE_AUDIO_COMPANION
)

# A watch that tracks activity but has no heart rate sensor, like the Pebble Round 2.
pebble_unit_test(test_audio_companion_platform_no_hrm
  SOURCE test_audio_companion_platform.c
  MODULES rand
  SOURCES pebble/apps/common/services/audio_companion/watch_actions_platform.c
  DEFINES
    CONFIG_SERVICE_ACTIVITY
    CONFIG_SERVICE_AUDIO_COMPANION
)

pebble_unit_test(test_audio_companion_alarms
  SOURCES pebble/apps/common/services/audio_companion/watch_actions_alarms.c
  DEFINES CONFIG_SPEAKER
)

pebble_unit_test(test_audio_companion_alarms_no_speaker
  SOURCE test_audio_companion_alarms.c
  SOURCES pebble/apps/common/services/audio_companion/watch_actions_alarms.c
)

pebble_unit_test(test_audio_companion_timers
  MODULES settings
  SOURCES
    pebble/apps/common/services/audio_companion/watch_actions_timers.c
    tests/unit/support/fakes/fake_rtc.c
    pebble/tests/unit/support/fakes/fake_tz_storage.c
)

# The recorder's 40 ms DMA periods, which the watch builds; test_mic_source covers the 20 ms ones.
pebble_unit_test(test_mic_source_deep_wfi
  SOURCES
    pebble/apps/common/services/mic_manager/mic_source.c
  DEFINES
    CONFIG_MIC_SF32LB_CAPTURE_DEEP_WFI
    CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS=1
    CONFIG_SERVICE_MIC_MANAGER_QUEUE_MAX_MS=320
    CONFIG_SERVICE_MIC_MANAGER_QUEUE_MIN_MS=128
    # The watch's scratch heap is the kernel heap, so the Bluetooth reserve applies.
    CONFIG_SCRATCH_HEAP_SHARED
    CONFIG_SERVICE_MIC_MANAGER_LOG_LEVEL=0
)
