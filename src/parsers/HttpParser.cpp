#include "../config/Configuration.h"
#include "../data/DataProcessing.h"

#ifdef ESP8266
  #include <ESPAsyncTCP.h>
#else
  #include <AsyncTCP.h>
#endif

#define HTTP_RX_MAX_SIZE 2560
#define HTTP_TX_MAX_SIZE 512

static AsyncClient* asyncHttpClient = nullptr;
static bool httpRequestInFlight = false;
static unsigned long httpRequestStartTime = 0;

// Persistent buffer allocated once while HTTP mode is active
static char* httpRxBuf = nullptr;
static size_t httpRxLen = 0;

static char parsedHost[64];
static char parsedPath[192];
static uint16_t parsedPort = 80;

// Zero-allocation Base64 encoder stored in PROGMEM
static const char B64_CHARS[] PROGMEM = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t encodeBase64(const uint8_t* input, size_t inputLen, char* output, size_t outputMaxLen) {
    size_t i = 0, j = 0;
    uint8_t charArray3[3];
    uint8_t charArray4[4];

    while (inputLen--) {
        charArray3[i++] = *(input++);
        if (i == 3) {
            charArray4[0] = (charArray3[0] & 0xfc) >> 2;
            charArray4[1] = ((charArray3[0] & 0x03) << 4) + ((charArray3[1] & 0xf0) >> 4);
            charArray4[2] = ((charArray3[1] & 0x0f) << 2) + ((charArray3[2] & 0xc0) >> 6);
            charArray4[3] = charArray3[2] & 0x3f;

            for (i = 0; i < 4; i++) {
                if (j + 1 >= outputMaxLen) { output[j] = '\0'; return j; }
                output[j++] = pgm_read_byte(&B64_CHARS[charArray4[i]]);
            }
            i = 0;
        }
    }

    if (i) {
        for (size_t k = i; k < 3; k++) charArray3[k] = '\0';

        charArray4[0] = (charArray3[0] & 0xfc) >> 2;
        charArray4[1] = ((charArray3[0] & 0x03) << 4) + ((charArray3[1] & 0xf0) >> 4);
        charArray4[2] = ((charArray3[1] & 0x0f) << 2) + ((charArray3[2] & 0xc0) >> 6);
        charArray4[3] = charArray3[2] & 0x3f;

        for (size_t k = 0; k < i + 1; k++) {
            if (j + 1 >= outputMaxLen) { output[j] = '\0'; return j; }
            output[j++] = pgm_read_byte(&B64_CHARS[charArray4[k]]);
        }
        while (i++ < 3) {
            if (j + 1 >= outputMaxLen) { output[j] = '\0'; return j; }
            output[j++] = '=';
        }
    }

    output[j] = '\0';
    return j;
}

static inline void resetRxBuffer() {
    httpRxLen = 0;
    if (httpRxBuf != nullptr) {
        httpRxBuf[0] = '\0';
    }
}

static inline void freeRxBuffer() {
    if (httpRxBuf != nullptr) {
        delete[] httpRxBuf;
        httpRxBuf = nullptr;
    }
    httpRxLen = 0;
}

// Parse URL into host, port, and path without heap allocations
static bool parseHttpUrl(const char* url) {
    if (url == nullptr || url[0] == '\0') return false;

    const char* p = url;
    if (strncmp_P(p, PSTR("http://"), 7) == 0) {
        p += 7;
    } else if (strncmp_P(p, PSTR("https://"), 8) == 0) {
        DEBUG_SERIAL.println(F("AsyncHTTP: HTTPS is not supported"));
        return false;
    }

    const char* slash = strchr(p, '/');
    size_t hostPortLen = slash ? (size_t)(slash - p) : strlen(p);

    if (slash) {
        strncpy(parsedPath, slash, sizeof(parsedPath) - 1);
        parsedPath[sizeof(parsedPath) - 1] = '\0';
    } else {
        strcpy_P(parsedPath, PSTR("/"));
    }

    char hostPort[80];
    if (hostPortLen >= sizeof(hostPort)) hostPortLen = sizeof(hostPort) - 1;
    memcpy(hostPort, p, hostPortLen);
    hostPort[hostPortLen] = '\0';

    char* colon = strchr(hostPort, ':');
    if (colon) {
        *colon = '\0';
        parsedPort = (uint16_t)atoi(colon + 1);
        if (parsedPort == 0) parsedPort = 80;
    } else {
        parsedPort = 80;
    }

    strncpy(parsedHost, hostPort, sizeof(parsedHost) - 1);
    parsedHost[sizeof(parsedHost) - 1] = '\0';

    return parsedHost[0] != '\0';
}

// Build Basic or Bearer Authorization header into stack buffer
static void buildAuthHeader(char* dest, size_t maxLen) {
    dest[0] = '\0';
    if (http_password == nullptr || http_password[0] == '\0') return;

    if (http_user == nullptr || http_user[0] == '\0' || strcasecmp_P(http_user, PSTR("token")) == 0) {
        snprintf_P(dest, maxLen, PSTR("Authorization: Bearer %s\r\n"), http_password);
    } else {
        char rawCreds[128];
        int rawLen = snprintf_P(rawCreds, sizeof(rawCreds), PSTR("%s:%s"), http_user, http_password);
        if (rawLen > 0 && rawLen < (int)sizeof(rawCreds)) {
            char b64Creds[180];
            encodeBase64((const uint8_t*)rawCreds, (size_t)rawLen, b64Creds, sizeof(b64Creds));
            snprintf_P(dest, maxLen, PSTR("Authorization: Basic %s\r\n"), b64Creds);
        }
    }
}

// Call once during setup when HTTP input mode is selected
void setupHttpParser() {
    if (httpRxBuf == nullptr) {
        httpRxBuf = new char[HTTP_RX_MAX_SIZE];
        if (httpRxBuf == nullptr) {
            DEBUG_SERIAL.println(F("AsyncHTTP: Failed to allocate persistent RX buffer"));
        }
    }
    resetRxBuffer();
}

// Call when switching away from HTTP mode at runtime to release RAM
void resetHttpParser() {
    if (asyncHttpClient != nullptr) {
        asyncHttpClient->close(true);
        delete asyncHttpClient;
        asyncHttpClient = nullptr;
    }
    freeRxBuffer();
    httpRequestInFlight = false;
}

void queryHTTP() {
    // Safety timeout (5 seconds) in case the remote host stops responding
    if (httpRequestInFlight) {
        if (millis() - httpRequestStartTime > 5000) {
            DEBUG_SERIAL.println(F("AsyncHTTP: Request timeout, aborting"));
            if (asyncHttpClient != nullptr) {
                asyncHttpClient->close(true);
            }
            resetRxBuffer();
            httpRequestInFlight = false;
        } else {
            return;
        }
    }

    if (!parseHttpUrl(http_server)) {
        return;
    }

    // Ensure buffer is allocated even if setupHttpParser() wasn't called explicitly
    if (httpRxBuf == nullptr) {
        setupHttpParser();
        if (httpRxBuf == nullptr) return;
    }

    if (asyncHttpClient == nullptr) {
        asyncHttpClient = new AsyncClient();
        if (asyncHttpClient == nullptr) {
            DEBUG_SERIAL.println(F("AsyncHTTP: Failed to allocate AsyncClient"));
            return;
        }

        asyncHttpClient->onConnect([](void* arg, AsyncClient* client) {
            char authHeader[220];
            buildAuthHeader(authHeader, sizeof(authHeader));

            char reqBuf[HTTP_TX_MAX_SIZE];
            int reqLen = snprintf_P(
                reqBuf,
                sizeof(reqBuf),
                PSTR("GET %s HTTP/1.0\r\nHost: %s\r\n%sConnection: close\r\n\r\n"),
                parsedPath,
                parsedHost,
                authHeader
            );

            if (reqLen > 0 && reqLen < (int)sizeof(reqBuf)) {
                client->write(reqBuf, reqLen);
            } else {
                DEBUG_SERIAL.println(F("AsyncHTTP: Request header exceeds buffer size"));
                client->close();
            }
        }, nullptr);

        asyncHttpClient->onData([](void* arg, AsyncClient* client, void* data, size_t len) {
            if (httpRxBuf == nullptr) return;

            if (httpRxLen + len < HTTP_RX_MAX_SIZE - 1) {
                memcpy(httpRxBuf + httpRxLen, data, len);
                httpRxLen += len;
                httpRxBuf[httpRxLen] = '\0';
            } else {
                DEBUG_SERIAL.println(F("AsyncHTTP: Receive buffer overflow"));
            }
        }, nullptr);

        asyncHttpClient->onDisconnect([](void* arg, AsyncClient* client) {
            if (httpRxBuf != nullptr && httpRxLen > 0) {
                // Locate end of HTTP headers (\r\n\r\n)
                char* bodyStart = strstr_P(httpRxBuf, PSTR("\r\n\r\n"));
                if (bodyStart != nullptr) {
                    if (strncmp_P(httpRxBuf, PSTR("HTTP/1."), 7) == 0 && strncmp_P(httpRxBuf + 9, PSTR("200"), 3) == 0) {
                        char* payload = bodyStart + 4;
                        char* jsonStart = strchr(payload, '{');
                        if (jsonStart != nullptr) {
                            JsonDocument json;
                            DeserializationError err = deserializeJson(json, jsonStart);
                            if (!err) {
                                if (strcmp(power_path, "") != 0) {
                                    setJsonPathPower(json);
                                } else {
                                    DEBUG_SERIAL.println(F("AsyncHTTP: No JSONPath for power data provided"));
                                }
                            } else {
                                DEBUG_SERIAL.printf_P(PSTR("AsyncHTTP: JSON parse error: %s\r\n"), err.c_str());
                            }
                        } else {
                            DEBUG_SERIAL.println(F("AsyncHTTP: No JSON object found in response"));
                        }
                    } else {
                        DEBUG_SERIAL.println(F("AsyncHTTP: HTTP status != 200 OK"));
                    }
                }
            }
            resetRxBuffer();
            httpRequestInFlight = false;
        }, nullptr);

        asyncHttpClient->onError([](void* arg, AsyncClient* client, int8_t error) {
            DEBUG_SERIAL.printf_P(PSTR("AsyncHTTP: Connection error %d\r\n"), error);
            resetRxBuffer();
            httpRequestInFlight = false;
        }, nullptr);
    }

    resetRxBuffer();
    httpRequestInFlight = true;
    httpRequestStartTime = millis();

    if (!asyncHttpClient->connect(parsedHost, parsedPort)) {
        DEBUG_SERIAL.println(F("AsyncHTTP: Failed to initiate connection"));
        resetRxBuffer();
        httpRequestInFlight = false;
    }
}
