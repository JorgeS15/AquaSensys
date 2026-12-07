# Third-party notices

AquaSensys is licensed under the PolyForm Noncommercial License 1.0.0 (see
[LICENSE](LICENSE)). The parts below come from other authors and keep their
own licenses, which the AquaSensys license does not change.

## Included in this repository

| Files | Author | License |
|---|---|---|
| `code/MCP3208.h`, `code/MCP3208.cpp` | sstaub, 2023 | MIT |

## Compiled into the firmware

The firmware binary is built (see `.github/workflows/build-firmware.yml`) with:

| Component | Version | Author | License |
|---|---|---|---|
| [Arduino core for ESP32](https://github.com/espressif/arduino-esp32) | 3.3.12 | Espressif Systems | LGPL-2.1 (core); ESP-IDF components under Apache-2.0 and others |
| [AsyncTCP](https://github.com/me-no-dev/AsyncTCP) | commit `ef448a8` | Hristo Gochkov | LGPL-2.1 or later |
| [ESPAsyncWebServer](https://github.com/me-no-dev/ESPAsyncWebServer) | commit `ad3741d` | Hristo Gochkov | LGPL-2.1 or later |
| [ArduinoJson](https://github.com/bblanchon/ArduinoJson) | 6.21.5 | Benoît Blanchon | MIT |
| [PubSubClient](https://github.com/knolleary/pubsubclient) | 2.8.0 | Nicholas O'Leary | MIT |

The LGPL components may be replaced: their source is available at the links
above, and this repository holds everything needed to rebuild the firmware
against a modified version of them.

## Loaded by the web UI

The web UI (`code/sd/`) loads [Font Awesome Free](https://fontawesome.com/license/free)
6.0.0 from cdnjs at run time; it is not bundled. Icons are CC BY 4.0, fonts
SIL OFL 1.1, code MIT.

## MIT License (for the MIT components above)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
