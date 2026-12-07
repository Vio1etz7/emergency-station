#ifndef BOX_CONFIG_H
#define BOX_CONFIG_H
#define BOX_WIFI_SSID "Vio1etz"
/* WPA2 hotspot passphrase must be 8-63 bytes; match the phone's setting. */
#define BOX_WIFI_PASSWORD "12345678"
/* 回退值：启动时先广播 WHO=GW 自动发现网关，找不到才用这里。
 * 该地址每次连热点都可能变化，正常情况下不需要改。 */
#define BOX_GATEWAY_IP "192.168.43.227"
#define BOX_REPORT_PORT 8888
#define BOX_COMMAND_PORT 8892
#define BOX_REPORT_MS 1000
#define BOX_REMOTE_MS 3000
#define BOX_GPS_STALE_MS 5000
/* Offline indication: two short beeps after a continuous valid GPS fix. */
#define BOX_GPS_FIX_NOTICE 1
#define BOX_GPS_FIX_CONFIRM_MS 3000
#define BOX_GPS_FIX_PULSE_MS 150
#define BOX_MOVE_THRESHOLD_METERS 20.0   /* 民用 GPS 静止漂移 3~10 米，5 米会一直误报 */
#define BOX_MOVE_BUZZ_MS 3000
/* Movement samples are taken at most once per second. */
#define BOX_MOVE_SAMPLE_MS 1000
#define BOX_MOVE_GAP_MS 2000
#if BOX_MOVE_SAMPLE_MS <= 0
#error "Movement sample interval must be positive"
#endif
/* Full URL, including device query. Empty: leave the NFC EEPROM unchanged.
 * Example: http://192.168.43.100:8080/inspect?device=HDPAP00008-325JPC4X0I
 * Setting a URL replaces the tag's existing NDEF user message on next boot. */
/* An IP address alone is invalid: supply the complete URL shown above,
 * replacing its host with the computer's actual Wi-Fi IPv4 address. */
#define BOX_INSPECTION_URL "http://192.168.43.234:8080/inspect?device=HDPAP00008-325JPC4X0I"
#endif
