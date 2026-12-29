# Source list for the single "main" component. One group per feature; keep each feature in its own directory.
set(srcs
    main.c
    bus/i2c_bus.c           # shared I2C bus (touch + haptics)
    diag/report.c           # hardware bring-up report
    diag/console.c          # serial debug console (DIAG_CONSOLE)
    display/display.c       # backlight + ST77916 LCD
    touch/touch.c           # CST816 touch
    haptics/haptics.c       # DRV2605L vibration driver
    storage/sdcard.c        # TF card, 4-bit SDMMC
    input/knob.c            # rotary knob
    ui/ui.c                 # LVGL start-up and input devices
    ui/ui_nav.c             # screen navigation
    ui/ui_home.c            # radial home menu
    ui/ui_settings.c        # brightness / screen timeout screen
    ui/ui_wifi.c            # Wi-Fi list and password screens
    ftp/ftp_server.c        # FTP server on the SD card
    library/library.c       # SD folder listing and media classification
    audio/audio.c           # playback engine and folder queue (I2S DAC)
    audio/pcm.c             # PCM sample-format conversion
    audio/audio_art.c       # embedded cover image decoding
    audio/id3_cover.c       # ID3 attached-picture parsing
    ui/ui_library.c         # library browser screen
    ui/ui_player.c          # now-playing controls
    clock/clock.c           # time zone + SNTP
    ui/ui_photos.c          # photo frame screen
    video/video.c           # MJPEG/AVI playback (hardware JPEG decoder)
    ui/ui_video.c           # video list + player screens
    ui/ui_clock.c           # clock screen
    timer/countdown.c       # countdown timer engine
    ui/ui_timer.c           # timer screen + alert
    ui/ui_ftp.c             # FTP on/off screen
    net/net.c               # Wi-Fi station manager
    ui/ui_placeholder.c     # "coming soon" screens
    settings/settings.c     # persistent settings (NVS)
    status/status.c         # network + battery icons
    power/idle.c            # dim / screen-off on inactivity
    power/power.c           # CPU frequency scaling, light sleep, load logging
    radio/stream.c          # internet radio download + ICY metadata
    radio/stations.c        # station list (radio.json on the SD card)
    ui/ui_radio.c           # radio station list + player
    audio/output.c          # audio output: DAC or Bluetooth, volume
    bt/bt.c                 # Bluetooth headphones/speakers (A2DP source + AVRCP)
    ui/ui_bt.c              # Bluetooth screen
    portal/portal.c         # Wi-Fi setup access point + DNS + web page (captive portal)
    portal/portal_proto.c   # DNS answer builder, form decoding, HTML escaping (host-tested)
    ui/ui_portal.c)         # "Set up from phone" screen

# REQUIRES lists the ESP-IDF components these files use; managed components (LVGL, LCD/touch drivers)
# come from idf_component.yml.
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS . bus diag display touch haptics storage input ui settings power status net ftp library clock audio timer video radio bt portal
                       REQUIRES esp_timer esp_pm esp_http_client esp-tls mbedtls esp_driver_jpeg nvs_flash esp_driver_gpio esp_driver_ledc esp_driver_spi esp_driver_i2c esp_driver_i2s esp_adc esp_wifi esp_netif esp_event lwip esp_netif bt
                                esp_driver_usb_serial_jtag esp_http_server
                                esp_jpeg esp_driver_sdmmc esp_lcd esp_psram spi_flash fatfs sdmmc vfs)
