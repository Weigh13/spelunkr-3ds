// In-app updates: find the newest release on GitHub, then download its .cia and
// install it with the system installer (AM), the way FBI does.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define UPD_REPO_API "https://api.github.com/repos/Weigh13/spelunkr-3ds/releases/latest"
#define UPD_PAGE     "github.com/Weigh13/spelunkr-3ds"

typedef struct {
    char     tag[24];        // e.g. "v1.1.0"
    char     url[256];       // the asset's browser_download_url
    uint32_t size;           // bytes
    char     sha256[65];     // hex, from the asset's "digest" (empty if GitHub didn't give one)
} UpdRelease;

// Reads GitHub's "latest release" JSON. asset: file name to pick (e.g. "spelunkr3ds.cia").
// Returns 1 if the tag and that asset were found.
int upd_parse_release(const char* json, const char* asset, UpdRelease* out);

// Compares "v1.2.3" / "1.2.3" versions: -1 (a older), 0, 1 (a newer); -2 if either won't parse.
int upd_version_cmp(const char* a, const char* b);

// Reads the title ID and title version from a CIA's TMD. Needs the start of the
// file (the TMD sits about 12 KB in). Returns 1 on success.
int upd_cia_title(const uint8_t* cia, size_t len, uint64_t* title_id, uint16_t* version);

// Small streaming SHA-256 (to check the download against GitHub's digest).
typedef struct { uint32_t h[8]; uint8_t buf[64]; uint64_t len; uint32_t n; } UpdSha;
void upd_sha_init(UpdSha* s);
void upd_sha_update(UpdSha* s, const void* data, size_t len);
void upd_sha_hex(UpdSha* s, char out[65]);

#ifdef __3DS__
typedef struct Http Http;
// Downloads r->url and installs it as a CIA (SD card). *done counts bytes as they
// arrive. Returns NULL on success, or a short message for the viewer.
const char* upd_install(Http* h, const UpdRelease* r, volatile uint32_t* done, volatile int* cancel);
#endif
