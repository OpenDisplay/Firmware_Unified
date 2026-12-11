#ifndef OD_ODF_H
#define OD_ODF_H

#include "od_span.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Write OD_ODF_HEADER_SIZE bytes for the display and its effective stored code map.
 * digest is the payload CRC-32. Returns false for a missing display or short output. */
bool od_odf_build(const struct DisplayConfig *display, uint32_t digest, od_mut_span_t out);

/* Compare a file's header with the output of od_odf_build(). file_size includes the
 * header, and frame_size is the payload length expected by the device's full-frame
 * START. On success, write the file's digest if digest is non-NULL. */
bool od_odf_fits(od_span_t header, uint64_t file_size, od_span_t expected,
                 uint32_t frame_size, uint32_t *digest);

/* CRC-32 of the 15 identity bytes in a built header. Returns 0 for a short header. */
uint32_t od_odf_identity_crc(od_span_t header);

#ifdef __cplusplus
}
#endif

#endif /* OD_ODF_H */
