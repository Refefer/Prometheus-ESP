/*
 * Secrets in NVS, deliberately separate from the JSON config on LittleFS.
 *
 * Three reasons for the split: the WiFi driver needs an NVS partition anyway;
 * a corrupt config file still leaves the device on the network and therefore
 * recoverable; and config.json stays safe to `cat` over serial, screenshot, or
 * paste into a bug report.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SECRETS_SSID_MAX 33    /* 32 + NUL */
#define SECRETS_PASS_MAX 65    /* 64 + NUL */
#define SECRETS_AUTH_MAX 513   /* bearer tokens get long */

bool      secrets_have_wifi(void);
esp_err_t secrets_get_wifi(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap);
esp_err_t secrets_set_wifi(const char *ssid, const char *pass);
esp_err_t secrets_clear_wifi(void);

/* Per-endpoint auth, keyed by endpoint id. NVS keys are capped at 15 chars;
 * "ep%u_auth" is 12 at the largest id a uint16 holds, so there is room.
 *
 * The stored value is the credential itself: the token for Bearer, and
 * "user:password" for Basic. It is set over HTTP (POST /endpoints/<id>/auth)
 * and never appears in config.json, which only says which kind to send. */
esp_err_t secrets_get_ep_auth(uint16_t ep_id, char *buf, size_t cap);
esp_err_t secrets_set_ep_auth(uint16_t ep_id, const char *value);
esp_err_t secrets_del_ep_auth(uint16_t ep_id);

/*
 * The complete Authorization header value for an endpoint: "Bearer <token>"
 * or "Basic <base64(user:password)>". `kind` is the endpoint's auth_kind_t
 * (1 = Bearer, 2 = Basic). Fails, with `out` empty, when no credential is
 * stored or the kind is not one of those -- so "wants auth but has none" is
 * visible to the caller rather than silently sent bare.
 */
#define SECRETS_AUTH_HEADER_MAX 704   /* "Basic " + base64 of 512 bytes + NUL */
esp_err_t secrets_ep_auth_header(uint16_t ep_id, int kind, char *out, size_t cap);

/*
 * The config-push token.
 *
 * Generated on first use and kept in NVS beside the WiFi credentials, so it
 * never appears in config.json -- which is the file you would paste into an
 * issue or copy off the device.
 *
 * Three stored states, and they are different: no key at all (a device that
 * has never had one -- secrets_get_token mints it), an empty value (switched
 * off on purpose -- returned as "", and nothing is minted), and a token.
 */
#define SECRETS_TOKEN_MAX 65          /* up to 64 chars + NUL */
#define SECRETS_TOKEN_GEN 16          /* what a generated one is */
esp_err_t secrets_get_token(char *buf, size_t cap);
esp_err_t secrets_new_token(char *buf, size_t cap);
/* Set it explicitly, so a token can be pinned to something a script already
 * knows rather than copied off the screen. Empty disables the push endpoint
 * rather than leaving it open, and it stays disabled until a token is set or
 * generated. One longer than SECRETS_TOKEN_MAX - 1 is refused
 * (ESP_ERR_INVALID_SIZE) rather than stored where it could never be read
 * back. */
esp_err_t secrets_set_token(const char *tok);

/* Factory reset: wipes the whole namespace. */
esp_err_t secrets_erase_all(void);
