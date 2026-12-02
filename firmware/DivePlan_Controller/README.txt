DivePlan permanent ESP32 controller

This is a one-time controller firmware install. Mission movement changes are sent as data from the ESP32-hosted web editor; they do not require compiling or uploading another sketch.

Arduino IDE requirements:
- ESP32 Arduino core 3.2.0 or compatible
- ESP32 Dev Module board
- MAVLink Arduino library 2.0.35
- ArduinoJson 7.x
- 4 MB flash partition: Huge APP (3 MB No OTA / 1 MB SPIFFS), if available

Open DivePlan_Controller.ino and upload it to the ESP32 over USB once. The web interface assets are embedded in web_assets.h in this folder. Mission records are stored in LittleFS, with alternating slots so the last valid mission remains selected if a write is interrupted.

The ESP32 prints its Wi-Fi name, generated password, and local page URL to Serial Monitor at 115200 baud. The default SSID is DivePlan-AUV; the password is generated on first boot and persisted in ESP32 Preferences.

Pixhawk TELEM2 wiring remains GPIO16 RX <- Pixhawk TX Pin 2, GPIO17 TX -> Pixhawk RX Pin 3, and GND -> Pin 6. UART baud is 57600. Do not connect a 5 V UART signal to the ESP32.

Connect to the hotspot and open http://192.168.4.1/. The ESP32 serves the full DivePlan editor locally. Send mission stores data only; Start begins execution after preflight. Stop requires Wi-Fi range. If Wi-Fi is lost underwater, an active mission continues onboard. Use an independent propulsion cutoff.
