/* od_ab_record -- one small object kept as two separately erasable copies in internal flash.
 *
 * Plain C over three flash operations (od_ab_flash_*), so the host tests run it against a fake that
 * can cut power at any step. Results are od_hal_nvs codes.
 *
 * COPY LAYOUT. A copy is one erase unit: an 8-byte format marker, the body padded to the write
 * block, two status words [begun:4][done:4], and a 16-byte trailer in the copy's last bytes:
 * [len:4][seq:4][check:4][magic:4], little endian, the check being CRC-32 over the body, then the
 * stored length and sequence. The marker is programmed first after each erase; the magic last,
 * alone. The status words lie outside the check and are each programmed to zero at most once.
 *
 * COMMITTED. A copy is the record when its check matches and every bit the magic sets is set.
 * The magic is programmed from erased, so this holds both when its program was cut (the record
 * then reads as written: a cut write may leave the old record or the new one) and when the magic
 * later loses a programmed bit. A copy is given up (decommitted) by zeroing the magic, then the
 * check; a check matching under a magic with bits cleared but not zero is DAMAGED: a decommit cut
 * part way, or a committed magic that lost a bit the other way. Neither can be told apart, so a
 * damaged copy never proves absence and never lets an older record stand in front of it (EIO).
 *
 * REPLACE writes the copy not holding the newest committed record (decommit, erase, marker, body,
 * trailer, magic, read back) with a sequence above every consistent copy. The newest committed
 * copy's record is never touched: only its begun word, before the other copy is, and its done
 * word once the new record reads back. While begun is set and done is not, that copy is the record
 * whatever the other shows short of a committed copy (a cut erase leaves bits that can read as
 * anything else). A replace that fails, or cannot read its record back, decommits it again,
 * so a later read returns the previous record, as the failure says. ERASE decommits the copy not
 * holding the record, then the record's, then erases both and requires every byte erased: a cut
 * leaves the record, absence, or EIO, never the older record.
 *
 * ABSENCE. ENOENT needs both copies erased, given up or torn, and not both torn or foreign. Apart
 * from a replace in progress, a corrupt committed copy, a damaged copy, two committed copies with one sequence, and foreign
 * bytes in both copies make the object EIO. Reads always come from flash: there is no cache to
 * disagree with it after a failed write.
 *
 * PREPARE erases an object that reads EIO only when neither copy carries the marker within a few
 * bits and neither is consistent: bytes this format never wrote (the residue of an earlier
 * partition layout), or what a cut erase left of a copy already given up, its own erase included.
 * Every copy this format touches carries the marker from the program after its erase, so a torn
 * write, a decommitted or a damaged copy is never taken for residue; a copy whose only programmed
 * bytes are a torn marker reads as erased. */
#ifndef OD_AB_RECORD_H
#define OD_AB_RECORD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OD_AB_TRAILER_SIZE 16u
#define OD_AB_MARK_SIZE    8u
#define OD_AB_STATUS_SIZE  8u
#define OD_AB_MAGIC        0x31424144u /* "DAB1" */

/* One object: two copies of copy_size bytes from base. */
typedef struct {
	uint32_t base;
	uint32_t copy_size;   /* one erase unit, a multiple of write_block */
	uint32_t write_block; /* power of two, at most four bytes */
} od_ab_media_t;

/* The flash under every object, implemented by the target (od_hal_nvs_records.c) and by the host
 * fake. Offsets are absolute within that flash; each returns 0 on success. */
int od_ab_flash_read(uint32_t off, void *buf, uint32_t len);
int od_ab_flash_write(uint32_t off, const void *buf, uint32_t len);
int od_ab_flash_erase(uint32_t off, uint32_t len);

/* Largest body one copy holds. */
uint32_t od_ab_capacity(const od_ab_media_t *m);

int od_ab_size(const od_ab_media_t *m, uint32_t *len_out);
int od_ab_read(const od_ab_media_t *m, uint32_t offset, void *buf, uint32_t len);
int od_ab_write(const od_ab_media_t *m, const void *record, uint32_t len);
int od_ab_erase(const od_ab_media_t *m);
/* ENOENT with *initialized set when it erased foreign residue; otherwise od_ab_size()'s result. */
int od_ab_prepare(const od_ab_media_t *m, bool *initialized);

#ifdef __cplusplus
}
#endif

#endif
