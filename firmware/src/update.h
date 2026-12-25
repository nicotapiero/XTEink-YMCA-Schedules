// Downloads the latest images from the repo's "images" branch over Wi-Fi.
#pragma once
#include <Arduino.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <SDCardManager.h>
#include <WiFi.h>

// Optional built-in Wi-Fi details, used when the card has no wifi.txt.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#define WIFI_SSID ""
#define WIFI_PASSWORD ""
#endif

const char* const BASE_URL =
    "https://raw.githubusercontent.com/nicotapiero/XTEink-YMCA-Schedules/images/";

// wifi.txt: network name on the first line, password on the second.
inline bool connectWifi() {
  String text = SdMan.readFile("/wifi.txt");
  if (text.startsWith("\xEF\xBB\xBF")) text.remove(0, 3);  // byte order mark
  text.replace("\r", "");
  const int first = text.indexOf('\n');
  String ssid = first < 0 ? text : text.substring(0, first);
  String password = first < 0 ? String() : text.substring(first + 1);
  const int second = password.indexOf('\n');
  if (second >= 0) password.remove(second);
  if (!ssid.length()) {
    ssid = WIFI_SSID;
    password = WIFI_PASSWORD;
  }
  if (!ssid.length()) {
    Serial.println("No wifi.txt on the card and no secrets.h in the build");
    return false;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  const unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(200);
  Serial.printf("Wi-Fi status: %d\n", WiFi.status());
  return WiFi.status() == WL_CONNECTED;
}

// Saves one file, and succeeds only if every byte arrived.
inline bool download(NetworkClientSecure& client, const String& name, const String& path) {
  HTTPClient http;
  if (!http.begin(client, BASE_URL + name)) return false;
  const int status = http.GET();
  int remaining = http.getSize();
  bool ok = status == HTTP_CODE_OK && remaining > 0;
  if (ok) {
    FsFile file = SdMan.open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
    NetworkClient* stream = http.getStreamPtr();
    uint8_t buffer[512];
    unsigned long lastData = millis();
    ok = (bool)file;
    while (ok && remaining > 0 && millis() - lastData < 10000) {
      const int count = stream->read(buffer, min(remaining, (int)sizeof(buffer)));
      if (count > 0) {
        ok = file.write(buffer, count) == (size_t)count;
        remaining -= count;
        lastData = millis();
      } else {
        delay(5);
      }
    }
    ok = file.close() && ok && remaining == 0;
  }
  Serial.printf("%s: HTTP %d, %s\n", name.c_str(), status, ok ? "saved" : "FAILED");
  http.end();
  return ok;
}

// Downloads into a temporary folder and swaps it in only if everything arrived,
// so a dropped connection leaves the old schedules in place.
inline bool downloadAll() {
  NetworkClientSecure client;
  client.setInsecure();  // encrypted, but the server's identity isn't checked

  const char* temp = "/images.new";
  if (SdMan.exists(temp)) SdMan.removeDir(temp);
  if (!SdMan.ensureDirectoryExists(temp)) return false;

  auto fetch = [&](const String& name) {
    return download(client, name, String(temp) + "/" + name);
  };

  if (!fetch("manifest.txt")) return false;
  for (const char* name : {"menu_0.bmp", "menu_1.bmp", "menu_2.bmp", "menu_3.bmp",
                           "updating.bmp", "failed.bmp"})
    if (!fetch(name)) return false;

  const String manifest = SdMan.readFile("/images.new/manifest.txt");
  int start = 0;
  while (start < (int)manifest.length()) {
    int end = manifest.indexOf('\n', start);
    if (end < 0) end = manifest.length();
    String name = manifest.substring(start, end);
    name.trim();
    start = end + 1;
    if (!name.length()) continue;
    if (name.indexOf('/') >= 0 || !fetch(name)) return false;
  }

  if (SdMan.exists("/images") && !SdMan.removeDir("/images")) return false;
  return SdMan.rename(temp, "/images");
}

inline bool updateImages() {
  const bool ok = connectWifi() && downloadAll();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);  // save battery
  return ok;
}