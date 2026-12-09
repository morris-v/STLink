# Include paths of the Arduino core libraries, ONLY for libraries and the sketch (not for ESP-IDF: on Windows
# SPIFFS/src/SPIFFS.h shadowed IDF's spiffs.h). PlatformIO's LDF did not pass these paths between core libraries
# (FS.h, Network.h not found).
Import("env", "projenv")
import os
base = os.path.join(env.PioPlatform().get_package_dir("framework-arduinoespressif32"), "libraries")
libs = ["FS", "Network", "WiFi", "NetworkClientSecure", "HTTPClient", "SD", "SD_MMC", "SPIFFS", "LittleFS", "FFat",
        "SPI", "Update", "WebServer", "DNSServer", "ESPmDNS", "ArduinoOTA", "AsyncUDP", "Preferences", "Hash",
        "Ticker", "Wire", "ESP_I2S"]
paths = [os.path.join(base, l, "src") for l in libs]
for lb in env.GetLibBuilders():
    lb.env.AppendUnique(CPPPATH=paths)
projenv.AppendUnique(CPPPATH=paths)   # the sketch (src) too, without touching the ESP-IDF environment