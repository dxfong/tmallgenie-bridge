// Dummy vendor adapter: no microphone, no speaker, no ALSA, no PortAudio.
//
// Why this exists
// ---------------
// The upstream example/unix ships two adapters (ALSA / PortAudio) that open a
// real sound card at init time.  A container without /dev/snd still works for
// text-injection control (onTextRecognize only needs the gateway connected),
// but the ALSA adapter spins up a capture thread and mixer calls that spam
// logs and fail noisily.  This adapter replaces all of that with inert
// no-ops so the bridge can run headless in a slim container.
//
// Contract with the SDK (see include/GenieVendorAdapter.h):
//   * bizType/bizGroup/bizSecret/caCert -> NULL  => SDK uses its built-in
//     default biz (see README "限制说明": shared default biz may be
//     rate-limited / banned; set GENIE_BIZ_* env vars to override).
//   * macAddr -> stable, persisted value (GENIE_MAC env or generated once
//     into the account dir) so the guest activation is not treated as a
//     new device on every restart.
//   * uuid/accessToken -> read from GENIE_ACCOUNT_FILE (JSON), written by
//     GnVendor_updateAccount() after activation.  Must be persisted via a
//     Docker volume or the device re-activates on every start.
//   * pcmOut* -> accept and discard samples (TTS replies are swallowed).
//   * pcmIn*  -> return digital silence.  The recorder only starts after a
//     wakeup event, which this bridge never emits, so pcmIn is normally
//     never opened; returning zeros keeps it safe if it ever is.
//   * speaker volume/mute -> in-memory state only.

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cutils/memory_helper.h"
#include "cutils/log_helper.h"
#include "json/cJSON.h"
#include "GenieVendor.h"

#define TAG "GenieVendorDummy"

// Account file: uuid + accessToken written after activation.
// Default matches upstream example (relative to CWD).  Override with
// GENIE_ACCOUNT_FILE so the container can point at the mounted volume.
#ifndef GENIE_ACCOUNT_FILE_DEFAULT
#define GENIE_ACCOUNT_FILE_DEFAULT "GenieAccount.json"
#endif

static int  sGnSpeakerVolume = 50;
static bool sGnSpeakerMuted  = false;

static bool sGnAccountAuthorized = false;
static char sGnAccountUuid[512];
static char sGnAccountAccessToken[512];

// Stable MAC: env GENIE_MAC, else persisted to GENIE_MAC_FILE, else
// generated once from /dev/urandom and persisted.  A changing MAC makes
// the server treat every restart as a fresh guest device.
static char sGnMacAddr[32];
static bool sGnMacInit = false;

static const char *account_file_path(void)
{
    const char *p = getenv("GENIE_ACCOUNT_FILE");
    return (p && p[0]) ? p : GENIE_ACCOUNT_FILE_DEFAULT;
}

static const char *mac_file_path(void)
{
    const char *p = getenv("GENIE_MAC_FILE");
    return (p && p[0]) ? p : "GenieMac.txt";
}

static bool load_mac_from_file(void)
{
    FILE *f = fopen(mac_file_path(), "rb");
    if (f == NULL) return false;
    if (fread(sGnMacAddr, 1, sizeof(sGnMacAddr) - 1, f) <= 0) {
        fclose(f);
        return false;
    }
    fclose(f);
    sGnMacAddr[sizeof(sGnMacAddr) - 1] = '\0';
    // Validate format: 17 chars, colons at 2/5/8/11/14.
    if (strlen(sGnMacAddr) != 17 ||
        sGnMacAddr[2] != ':' || sGnMacAddr[5] != ':' ||
        sGnMacAddr[8] != ':' || sGnMacAddr[11] != ':' ||
        sGnMacAddr[14] != ':')
        return false;
    return true;
}

static void save_mac_to_file(void)
{
    FILE *f = fopen(mac_file_path(), "wb");
    if (f == NULL) return;
    fwrite(sGnMacAddr, 1, strlen(sGnMacAddr), f);
    fclose(f);
}

static void init_mac(void)
{
    if (sGnMacInit) return;
    sGnMacInit = true;

    const char *env_mac = getenv("GENIE_MAC");
    if (env_mac && env_mac[0]) {
        snprintf(sGnMacAddr, sizeof(sGnMacAddr), "%s", env_mac);
        return;
    }
    if (load_mac_from_file())
        return;

    // Generate a locally-administered unicast MAC (OUI bit set).
    unsigned char b[6];
    FILE *r = fopen("/dev/urandom", "rb");
    if (r != NULL) {
        if (fread(b, 1, sizeof(b), r) != sizeof(b))
            memset(b, 0x42, sizeof(b));
        fclose(r);
    } else {
        memset(b, 0x42, sizeof(b));
    }
    b[0] = (b[0] & 0xFE) | 0x02; // locally administered, unicast
    snprintf(sGnMacAddr, sizeof(sGnMacAddr),
             "%02x:%02x:%02x:%02x:%02x:%02x",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    save_mac_to_file();
    OS_LOGW(TAG, "generated persistent MAC %s -> %s", sGnMacAddr, mac_file_path());
}

// vendor init: load persisted credentials, nothing else.
bool GnVendor_init()
{
    init_mac();

    char buffer[1024] = {0};
    cJSON *rootJson = NULL, *uuidJson = NULL, *accessTokenJson = NULL;
    char *uuidStr = NULL, *accessTokenStr = NULL;
    FILE *file = fopen(account_file_path(), "rb");
    if (file != NULL) {
        if (fread(buffer, 1, sizeof(buffer) - 1, file) > 0) {
            rootJson = cJSON_Parse(buffer);
            if (rootJson != NULL) {
                uuidJson = cJSON_GetObjectItem(rootJson, "uuid");
                accessTokenJson = cJSON_GetObjectItem(rootJson, "accessToken");
                if (uuidJson != NULL && accessTokenJson != NULL) {
                    uuidStr = cJSON_GetStringValue(uuidJson);
                    accessTokenStr = cJSON_GetStringValue(accessTokenJson);
                }
            }
        }
        fclose(file);
    }
    if (uuidStr != NULL && accessTokenStr != NULL &&
        strlen(uuidStr) < sizeof(sGnAccountUuid) &&
        strlen(accessTokenStr) < sizeof(sGnAccountAccessToken)) {
        snprintf(sGnAccountUuid, sizeof(sGnAccountUuid), "%s", uuidStr);
        snprintf(sGnAccountAccessToken, sizeof(sGnAccountAccessToken), "%s", accessTokenStr);
        sGnAccountAuthorized = true;
        OS_LOGW(TAG, "loaded persisted account uuid=%s", sGnAccountUuid);
    } else {
        OS_LOGW(TAG, "no persisted account, will guest-activate");
    }
    if (rootJson != NULL)
        cJSON_Delete(rootJson);
    return true;
}

// system & account info
const char *GnVendor_bizType()
{
    const char *v = getenv("GENIE_BIZ_TYPE");
    return (v && v[0]) ? v : NULL; // NULL => SDK default biz
}

const char *GnVendor_bizGroup()
{
    const char *v = getenv("GENIE_BIZ_GROUP");
    return (v && v[0]) ? v : NULL;
}

const char *GnVendor_bizSecret()
{
    const char *v = getenv("GENIE_BIZ_SECRET");
    return (v && v[0]) ? v : NULL;
}

const char *GnVendor_caCert()
{
    const char *v = getenv("GENIE_CA_CERT");
    return (v && v[0]) ? v : NULL;
}

const char *GnVendor_macAddr()
{
    init_mac();
    return sGnMacAddr;
}

const char *GnVendor_uuid()
{
    return sGnAccountAuthorized ? sGnAccountUuid : NULL;
}

const char *GnVendor_accessToken()
{
    return sGnAccountAuthorized ? sGnAccountAccessToken : NULL;
}

void GnVendor_updateAccount(const char *uuid, const char *accessToken)
{
    if (uuid == NULL || accessToken == NULL) return;

    cJSON *rootJson = cJSON_CreateObject();
    cJSON_AddItemToObject(rootJson, "uuid", cJSON_CreateString(uuid));
    cJSON_AddItemToObject(rootJson, "accessToken", cJSON_CreateString(accessToken));
    char *text = cJSON_PrintUnformatted(rootJson);
    if (text != NULL) {
        FILE *file = fopen(account_file_path(), "wb");
        if (file != NULL) {
            fwrite(text, 1, strlen(text), file);
            fclose(file);
            OS_LOGW(TAG, "persisted account -> %s", account_file_path());
        }
        OS_FREE(text);
    }
    cJSON_Delete(rootJson);

    if (strlen(uuid) < sizeof(sGnAccountUuid) &&
        strlen(accessToken) < sizeof(sGnAccountAccessToken)) {
        snprintf(sGnAccountUuid, sizeof(sGnAccountUuid), "%s", uuid);
        snprintf(sGnAccountAccessToken, sizeof(sGnAccountAccessToken), "%s", accessToken);
        sGnAccountAuthorized = true;
    }
}

// audio pcm out: swallow everything (no speaker in the container).
void *GnVendor_pcmOutOpen(int sampleRate, int channelCount, int bitsPerSample)
{
    OS_LOGD(TAG, "pcmOutOpen (dummy): %dHz %dch %dbits",
            sampleRate, channelCount, bitsPerSample);
    return (void *)0x1; // non-NULL sentinel handle
}

int GnVendor_pcmOutWrite(void *handle, void *buffer, unsigned int size)
{
    (void)handle; (void)buffer;
    return (int)size; // report all consumed
}

void GnVendor_pcmOutClose(void *handle)
{
    (void)handle;
}

// audio pcm in: return silence, never block.
void *GnVendor_pcmInOpen(int sampleRate, int channelCount, int bitsPerSample)
{
    OS_LOGD(TAG, "pcmInOpen (dummy): %dHz %dch %dbits",
            sampleRate, channelCount, bitsPerSample);
    return (void *)0x2; // non-NULL sentinel handle
}

int GnVendor_pcmInRead(void *handle, void *buffer, unsigned int size)
{
    (void)handle;
    if (buffer != NULL && size > 0)
        memset(buffer, 0, size); // digital silence
    return (int)size;
}

void GnVendor_pcmInClose(void *handle)
{
    (void)handle;
}

// audio system: in-memory state only.
bool GnVendor_setSpeakerVolume(int volume)
{
    if (volume < 0 || volume > 100) return false;
    sGnSpeakerVolume = volume;
    return true;
}

int GnVendor_getSpeakerVolume()
{
    return sGnSpeakerVolume;
}

bool GnVendor_setSpeakerMuted(bool muted)
{
    sGnSpeakerMuted = muted;
    return true;
}

bool GnVendor_getSpeakerMuted()
{
    return sGnSpeakerMuted;
}
