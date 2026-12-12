#include "../config/Configuration.h"
#include "../data/DataProcessing.h"

#define HTTP_RX_RESERVE_SIZE 1024

static bool httpLinkUp = false;
static unsigned long httpLastRxTime = 0;
static String httpRxBuf;
static int httpBraceDepth = 0;
static bool httpInString = false;
static bool httpEscapeNext = false;

static inline void resetRxState() {
  httpRxBuf.reserve(HTTP_RX_RESERVE_SIZE);
  httpRxBuf.remove(0);
  httpBraceDepth = 0;
  httpInString = false;
  httpEscapeNext = false;
}

static void parseHttpPayload() {
  if (httpRxBuf.length() == 0) return;

  JsonDocument json;
  DeserializationError err = deserializeJson(json, httpRxBuf);

  resetRxState();

  if (err) {
    DEBUG_SERIAL.printf_P(PSTR("HTTP JSON parse error: %s\r\n"), err.c_str());
    return;
  }

  if (strcmp(power_path, "") == 0) {
    DEBUG_SERIAL.println(F("HTTP query: no JSONPath for power data provided"));
  } else {
    setJsonPathPower(json);
  }
}

// Optional: Call when switching away from HTTP at runtime to release the 1 KB buffer
void resetHttpParser() {
  if (httpLinkUp) {
    http->end();
    httpLinkUp = false;
  }
  httpRxBuf = String();
  httpBraceDepth = 0;
  httpInString = false;
  httpEscapeNext = false;
}

// 1. Place ahead of queryHTTP() in loop() — runs on every loop iteration
bool pollingHttp() {
  if (!httpLinkUp) {
    return false;
  }

  WiFiClient *sock = http->getStreamPtr();
  bool gotNewData = false;

  while (sock && sock->available()) {
    char c = sock->read();
    httpLastRxTime = millis();

    // Skip SSE prefixes ("data: ") or HTTP chunked-encoding hex headers before '{'
    if (httpBraceDepth == 0 && c != '{') {
      continue;
    }

    // Prevent heap reallocation beyond the reserved 1024-byte block
    if (httpRxBuf.length() >= HTTP_RX_RESERVE_SIZE) {
      DEBUG_SERIAL.println(F("HTTP buffer overflow, resetting"));
      resetRxState();
      continue;
    }

    httpRxBuf += c;

    if (httpEscapeNext) {
      httpEscapeNext = false;
    } else if (c == '\\' && httpInString) {
      httpEscapeNext = true;
    } else if (c == '"') {
      httpInString = !httpInString;
    } else if (!httpInString) {
      if (c == '{') {
        httpBraceDepth++;
      } else if (c == '}') {
        httpBraceDepth--;
        if (httpBraceDepth == 0) {
          parseHttpPayload();
          gotNewData = true;
        }
      }
    }
  }

  // Clean up immediately when a one-shot server closes the connection
  if (!http->connected() && (!sock || !sock->available())) {
    if (httpRxBuf.length() > 0) {
      parseHttpPayload();
      gotNewData = true;
    }
    http->end();
    httpLinkUp = false;
  }

  return gotNewData;
}

// 2. Called periodically (e.g., every 10s) after pollingHttp()
void queryHTTP() {
  static unsigned long lastQueryCall = 0;
  unsigned long now = millis();
  unsigned long detectedInterval = (lastQueryCall > 0) ? (now - lastQueryCall) : 10000UL;
  lastQueryCall = now;

  // Keeps persistent streams alive if data arrived within 2.5x the actual call interval (min 15s)
  unsigned long stallTimeout = max(15000UL, detectedInterval * 2 + detectedInterval / 2);

  if (httpLinkUp && http->connected() && (now - httpLastRxTime < stallTimeout)) {
    return;
  }

  if (httpLinkUp) {
    DEBUG_SERIAL.println(F("HTTP stream stalled or closed, reconnecting..."));
  } else {
    DEBUG_SERIAL.println(F("Querying HTTP source"));
  }

  http->end();
  resetRxState();

  http->useHTTP10(false);
  http->setReuse(true);
  http->begin(wifi_client, http_server);

  if (strlen(http_password) > 0) {
    if (strlen(http_user) == 0 || strcasecmp(http_user, "token") == 0) {
      char authHeader[sizeof(http_password) + 8];
      snprintf_P(authHeader, sizeof(authHeader), PSTR("Bearer %s"), http_password);
      http->addHeader(F("Authorization"), authHeader);
    } else {
      http->setAuthorization(http_user, http_password);
    }
  }

  http->setTimeout(2000);

  int httpCode = http->GET();
  if (httpCode == HTTP_CODE_OK) {
    httpLinkUp = true;
    httpLastRxTime = millis();
  } else {
    DEBUG_SERIAL.printf_P(PSTR("HTTP query failed, code: %d\r\n"), httpCode);
    http->end();
    httpLinkUp = false;
  }
}