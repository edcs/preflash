# ESP-IDF's own components

Preflash adds these to every build, as ESP-IDF does. They're ESP-IDF v5.4.2's, unmodified,
from its `components/` folder, without their tests:

- `esp_http_server`: Apache-2.0, as ESP-IDF.
- `http_parser`: MIT, see `http_parser/LICENSE.txt`.

Their sources are built with Preflash's `lwip/sockets.h` included first, so their sockets
are the simulated network's (see `runtime/src/net/sockets.cpp`). To update them, copy the
folders from a newer ESP-IDF over these, drop `test_apps/` and `sbom.yml`, and say the
version here.
