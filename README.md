# ESP32-S3 Remote Device Management and OTA

ESP32-S3 remote monitoring, MQTT control, and HTTPS OTA prototype built with
ESP-IDF and FreeRTOS.

## Features

- DHT22 temperature and humidity acquisition on GPIO4
- Active-high buzzer on GPIO5
- Wi-Fi reconnect using credentials stored in NVS
- MQTT telemetry publishing
- MQTT remote buzzer commands: `ON`, `OFF`, and `BEEP`
- HTTPS OTA triggered through MQTT
- 16 MB flash layout with two 4 MB OTA application partitions

## MQTT topics

- Telemetry: `esp32/neve/51402C/telemetry`
- Buzzer command: `esp32/neve/51402C/buzzer/set`
- OTA command: `esp32/neve/51402C/ota/set`

## Hardware

- ESP32-S3 N16R8 development board
- DHT22/AM2302 module
- Active-high buzzer module
- Breadboard and jumper wires

## Security note

Wi-Fi credentials are not stored in this repository or compiled into the
public OTA firmware. The firmware reads an existing station configuration from
ESP32 NVS.

## Firmware versions

- `2.0.0`: MQTT telemetry, remote buzzer control, and HTTPS OTA
- `2.0.1`: Adds `uptime_seconds` to each telemetry message
