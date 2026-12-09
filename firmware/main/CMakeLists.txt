file(GLOB THEME_FONTS ${CMAKE_CURRENT_LIST_DIR}/../../ui/fonts/font_*_*.c)
idf_component_register(
    SRCS main.c ble.c debug.c power_mgr.c wifi_mgr.c audio_ctrl.c weather_net.c ai_agent.c
         ../../ui/watch.c ../../ui/imu.c ../../ui/doodle.c
         ../../ui/shell.c ../../ui/apps.c ../../ui/voice.c
         ../../ui/profile.c ../../ui/theme.c ../../ui/phone.c
         ../../ui/mic.c ../../ui/maze.c
         ../../ui/app_weather.c ../../ui/app_ai.c ../../ui/app_wifi.c ../../ui/app_radar.c
         ${THEME_FONTS}
    INCLUDE_DIRS ../../ui .
)
