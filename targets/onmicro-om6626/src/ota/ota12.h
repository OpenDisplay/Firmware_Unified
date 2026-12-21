#pragma once
#include "update.h"
// A tick either scans one page, erases one sector, programs one page,
// or checks one page. Caller keeps the object immutable until completion.
enum ota_result { OTA_WAIT, OTA_DONE, OTA_ERROR };
bool ota_signed_hash(const uint8_t *digest, const uint8_t *signature);
bool ota_manifest(const uint8_t *data, unsigned len);
bool ota_resume_tick(uint32_t *offset, uint32_t *crc32);
bool ota_queue(uint32_t pos, const uint8_t *data, unsigned len);
enum ota_result ota_tick(void);
