# Next Train Info Screen

LED Matrix Display controlled by an ESP32 to display the next train at a given station.

Python files are for testing API Calls and proof of concept.

The CPP Sketch when loaded onto an ESP32 Dev Board connected to a HUB75 32x64 led Matrix Display will show the next 2 trains leaving the selected station.

Stations can be selected by visiting the IP address shown on the screen and choosing from the dropdown.

**Note**: The ESP32 must be connected to WiFi, change the SSID and Password in the sketch as required.

Thanks to [RJM](https://rjm.ie) for Irish Rail API Wrapper.


 1. Open Arduino IDE (2.x recommended)
  2. Install board support if not already done:
    - Preferences → Additional boards URLs → add
  https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json
    - Boards Manager → search "esp32" → install "esp32 by Espressif"
  3. Install libraries (Tools → Manage Libraries):
    - ArduinoJson by Benoit Blanchon
    - ESP Async WebServer by lacamera (or AsyncTCP + ESPAsyncWebServer)
    - ESP32-HUB75-MatrixPanel-I2S-DMA by mrfaptastic
  4. Paste the code into a new sketch (or replace main-sketch.ino)
  5. Fill in your WiFi credentials at the top (WIFI_SSID, WIFI_PASS)
  6. Select your board: Tools → Board → ESP32 Arduino → your ESP32 variant (e.g. "ESP32 Dev Module")
  7. Select the port: Tools → Port → whichever COM port the ESP32 is on
  8. Upload: Click the upload arrow (or Ctrl+U) — it'll compile then flash