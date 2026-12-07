#include "secrets.h"

#include "esp_log.h"
#include "nvs.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <string.h>

static const char *TAG    = "secrets";
static const char *NVS_NS = "prompanel";

static const char *KEY_SSID = "wifi_ssid";
static const char *KEY_PASS = "wifi_pass";

static esp_err_t get_str(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, dst, &len);
    if (err != ESP_OK && cap > 0) dst[0] = '\0';
    return err;
}

bool secrets_have_wifi(void)
{
    char ssid[SECRETS_SSID_MAX] = "";
    if (secrets_get_wifi(ssid, sizeof(ssid), NULL, 0) != ESP_OK) return false;
    return ssid[0] != '\0';
}

esp_err_t secrets_get_wifi(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    if (ssid && ssid_cap) ssid[0] = '\0';
    if (pass && pass_cap) pass[0] = '\0';

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;      /* namespace absent on a fresh device */

    /* The SSID's own result is the answer: "none stored" and "stored but it
     * does not fit your buffer" are both not-ok, so a caller trusting the
     * return value cannot end up joining an empty name. A missing password is
     * an open network, which is fine. */
    if (ssid && ssid_cap) err = get_str(h, KEY_SSID, ssid, ssid_cap);
    if (pass && pass_cap) get_str(h, KEY_PASS, pass, pass_cap);
    nvs_close(h);
    return err;
}

esp_err_t secrets_set_wifi(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, KEY_SSID, ssid ? ssid : "");
    /*
     * A NULL password means "keep whatever is stored". That is what lets the
     * settings screen show an empty password box without an empty box meaning
     * "erase my password" -- the single most annoying way to lose a WPA
     * passphrase you typed on a touchscreen.
     */
    if (err == ESP_OK && pass != NULL) err = nvs_set_str(h, KEY_PASS, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    /* Never log the password, and never log the SSID at anything above debug:
     * serial logs get pasted into issues. */
    ESP_LOGI(TAG, "wifi credentials %s", err == ESP_OK ? "stored" : "NOT stored");
    return err;
}

esp_err_t secrets_clear_wifi(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_erase_key(h, KEY_SSID);
    nvs_erase_key(h, KEY_PASS);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void ep_key(uint16_t ep_id, char *out, size_t cap)
{
    snprintf(out, cap, "ep%u_auth", (unsigned)ep_id);
}

esp_err_t secrets_get_ep_auth(uint16_t ep_id, char *buf, size_t cap)
{
    if (buf && cap) buf[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    char key[16];
    ep_key(ep_id, key, sizeof(key));
    err = get_str(h, key, buf, cap);
    nvs_close(h);
    return err;
}

esp_err_t secrets_set_ep_auth(uint16_t ep_id, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char key[16];
    ep_key(ep_id, key, sizeof(key));
    err = nvs_set_str(h, key, value ? value : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t secrets_del_ep_auth(uint16_t ep_id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char key[16];
    ep_key(ep_id, key, sizeof(key));
    nvs_erase_key(h, key);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t secrets_ep_auth_header(uint16_t ep_id, int kind, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return ESP_ERR_INVALID_ARG;
    out[0] = '\0';

    /* Static: 513 bytes is too much for the stacks this is called on, and it
     * is only ever called from one task at a time per caller. Wiped after. */
    static char cred[SECRETS_AUTH_MAX];
    static SemaphoreHandle_t lock;
    if (lock == NULL) lock = xSemaphoreCreateMutex();
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = secrets_get_ep_auth(ep_id, cred, sizeof(cred));
    if (err == ESP_OK && cred[0] == '\0') err = ESP_ERR_NOT_FOUND;

    if (err != ESP_OK) {
        /* nothing to build from */
    } else if (kind == 1) {
        int n = snprintf(out, cap, "Bearer %s", cred);
        err = (n > 0 && (size_t)n < cap) ? ESP_OK : ESP_ERR_INVALID_SIZE;
    } else if (kind == 2) {
        static const char pre[] = "Basic ";
        size_t plen = sizeof(pre) - 1, olen = 0;
        if (cap <= plen) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            memcpy(out, pre, plen);
            int rc = mbedtls_base64_encode((unsigned char *)out + plen,
                                           cap - plen - 1, &olen,
                                           (const unsigned char *)cred,
                                           strlen(cred));
            if (rc == 0) { out[plen + olen] = '\0'; err = ESP_OK; }
            else         { err = ESP_ERR_INVALID_SIZE; }
        }
    } else {
        err = ESP_ERR_NOT_SUPPORTED;
    }

    memset(cred, 0, sizeof(cred));
    if (lock) xSemaphoreGive(lock);
    if (err != ESP_OK) out[0] = '\0';
    return err;
}

static const char *KEY_TOKEN = "push_token";

esp_err_t secrets_new_token(char *buf, size_t cap)
{
    if (cap < SECRETS_TOKEN_MAX) return ESP_ERR_INVALID_SIZE;

    /* esp_random draws from the hardware RNG, which is properly seeded once
     * the radio is up -- which it is, because a token is only useful to
     * something that can reach the device over the network. */
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < SECRETS_TOKEN_GEN; i++) {
        buf[i] = hex[esp_random() & 0x0F];
    }
    buf[SECRETS_TOKEN_GEN] = '\0';

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, KEY_TOKEN, buf);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    /* Never logged: it is shown on the device's own screen, which is the one
     * place that needs no second channel to reach. */
    ESP_LOGI(TAG, "push token regenerated");
    return err;
}

esp_err_t secrets_set_token(const char *tok)
{
    /* Stored longer than the buffer everyone reads it into, it could never be
     * read back -- and the reader used to take that for "no token yet" and
     * replace it with a random one. */
    if (tok && strlen(tok) >= SECRETS_TOKEN_MAX) return ESP_ERR_INVALID_SIZE;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, KEY_TOKEN, tok ? tok : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t secrets_get_token(char *buf, size_t cap)
{
    if (cap < SECRETS_TOKEN_MAX) return ESP_ERR_INVALID_SIZE;
    buf[0] = '\0';

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t len = cap;
        err = nvs_get_str(h, KEY_TOKEN, buf, &len);
        nvs_close(h);
        /* Stored and empty is "switched off", and is returned as such. */
        if (err == ESP_OK) return ESP_OK;
        buf[0] = '\0';
    }
    /*
     * Only a key that has never existed is a first use. Any other failure --
     * a value too long for this buffer, a read error -- is reported, because
     * minting over it destroys a token somebody chose.
     */
    if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    return secrets_new_token(buf, cap);
}

esp_err_t secrets_erase_all(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "all secrets erased");
    return err;
}
