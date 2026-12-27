/* od_ab_record.c -- see od_ab_record.h. */
#include "od_ab_record.h"

#include <string.h>

#include "od_config_store.h"
#include "od_hal_nvs.h"

#define CHUNK      64u
#define MAGIC_SIZE 4u
#define CHECK_OFF  8u  /* within the trailer */
#define MAGIC_OFF  12u
#define STATUS_OFF (OD_AB_STATUS_SIZE + OD_AB_TRAILER_SIZE) /* from the copy's end */
#define DONE_OFF   4u                                         /* within the status words */

/* Marker bits a copy may lose and still count as one this format wrote. */
#define MARK_TOLERANCE 8u

static const uint8_t s_mark[OD_AB_MARK_SIZE] = { 'O', 'D', 'A', 'B', 0x5Au, 0xC3u, 0x96u, 0x0Fu };

typedef enum {
	COPY_IO = 0,      /* could not be read */
	COPY_EMPTY,       /* every byte after the marker erased */
	COPY_VALID,       /* consistent, every magic bit set: committed */
	COPY_CORRUPT,     /* inconsistent under a magic program that had begun */
	COPY_DECOMMITTED, /* consistent, magic zero: given up, its check not yet zeroed */
	COPY_DAMAGED,     /* consistent, a magic bit cleared, not zero */
	COPY_FOREIGN,     /* anything else: torn, given up, or bytes this format never wrote */
} copy_state_t;

typedef struct {
	copy_state_t state;
	uint32_t len;
	uint32_t seq;
	bool marked;
	bool replacing; /* VALID only: a replace of the other copy began and has not finished */
	bool pending;   /* VALID only: the replace-begun word has been programmed */
} copy_t;

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* The marker and the magic must each be programmable on their own. */
static bool geometry_ok(const od_ab_media_t *m)
{
	return m != NULL && m->write_block != 0u && m->write_block <= MAGIC_SIZE &&
	       (m->write_block & (m->write_block - 1u)) == 0u && m->copy_size % m->write_block == 0u &&
	       m->copy_size > OD_AB_MARK_SIZE + OD_AB_STATUS_SIZE + OD_AB_TRAILER_SIZE;
}

uint32_t od_ab_capacity(const od_ab_media_t *m)
{
	return geometry_ok(m) ? m->copy_size - OD_AB_MARK_SIZE - OD_AB_STATUS_SIZE - OD_AB_TRAILER_SIZE
			      : 0u;
}

static uint32_t copy_base(const od_ab_media_t *m, unsigned index)
{
	return m->base + index * m->copy_size;
}

/* The trailer check covers the body, then the stored length and sequence. */
static uint32_t trailer_crc(uint32_t body, const uint8_t t[OD_AB_TRAILER_SIZE])
{
	return od_config_store_crc32_update(body, t, 8u);
}

static bool body_crc(const od_ab_media_t *m, unsigned index, uint32_t len, uint32_t *crc)
{
	uint8_t buf[CHUNK];

	*crc = 0u;
	for (uint32_t off = 0u; off < len; off += CHUNK) {
		const uint32_t n = len - off < CHUNK ? len - off : CHUNK;
		if (od_ab_flash_read(copy_base(m, index) + OD_AB_MARK_SIZE + off, buf, n) != 0) {
			return false;
		}
		*crc = od_config_store_crc32_update(*crc, buf, n);
	}
	return true;
}

/* Every byte from `from` to the end of the copy erased. *io is set on a read error. */
static bool blank_from(const od_ab_media_t *m, unsigned index, uint32_t from, bool *io)
{
	uint8_t buf[CHUNK];

	*io = false;
	for (uint32_t off = from; off < m->copy_size; off += CHUNK) {
		const uint32_t n = m->copy_size - off < CHUNK ? m->copy_size - off : CHUNK;
		if (od_ab_flash_read(copy_base(m, index) + off, buf, n) != 0) {
			*io = true;
			return false;
		}
		for (uint32_t i = 0u; i < n; ++i) {
			if (buf[i] != 0xFFu) {
				return false;
			}
		}
	}
	return true;
}

static unsigned bits(uint8_t v)
{
	unsigned n = 0u;

	for (; v != 0u; v &= (uint8_t)(v - 1u)) {
		++n;
	}
	return n;
}

static copy_t inspect(const od_ab_media_t *m, unsigned index)
{
	uint8_t t[OD_AB_TRAILER_SIZE];
	uint8_t mark[OD_AB_MARK_SIZE];
	uint8_t status[OD_AB_STATUS_SIZE];
	copy_t c = { COPY_IO, 0u, 0u, false, false, false };
	unsigned distance = 0u;
	uint32_t crc = 0u;
	bool io;

	if (od_ab_flash_read(copy_base(m, index), mark, sizeof mark) != 0 ||
	    od_ab_flash_read(copy_base(m, index) + m->copy_size - OD_AB_TRAILER_SIZE, t, sizeof t) != 0) {
		return c;
	}
	for (unsigned i = 0u; i < sizeof mark; ++i) {
		distance += bits((uint8_t)(mark[i] ^ s_mark[i]));
	}
	c.marked = distance <= MARK_TOLERANCE;
	const uint32_t magic = get32(t + MAGIC_OFF);
	c.len = get32(t);
	c.seq = get32(t + 4);
	const bool sized = c.len <= od_ab_capacity(m);
	if (sized && !body_crc(m, index, c.len, &crc)) {
		return c;
	}
	const bool consistent = sized && trailer_crc(crc, t) == get32(t + CHECK_OFF);
	/* The magic is programmed last, from erased, so every bit of it set means its program had
	 * begun over a whole trailer: a lost bit or a cut magic program both read as the record. */
	const bool committed = (magic & OD_AB_MAGIC) == OD_AB_MAGIC;
	if (consistent) {
		c.state = committed ? COPY_VALID : magic == 0u ? COPY_DECOMMITTED : COPY_DAMAGED;
		if (c.state == COPY_VALID) {
			if (od_ab_flash_read(copy_base(m, index) + m->copy_size - STATUS_OFF, status,
					     sizeof status) != 0) {
				c.state = COPY_IO;
				return c;
			}
			/* Each word only ever goes from erased towards zero, once: any bit cleared means
			 * its program began. */
			c.pending = get32(status) != UINT32_MAX;
			c.replacing = c.pending && get32(status + DONE_OFF) == UINT32_MAX;
		}
	} else if (blank_from(m, index, OD_AB_MARK_SIZE, &io)) {
		c.state = COPY_EMPTY;
	} else if (io) {
		c.state = COPY_IO;
	} else {
		c.state = committed && magic != UINT32_MAX ? COPY_CORRUPT : COPY_FOREIGN;
	}
	return c;
}

static bool absent(const copy_t *c)
{
	return c->state == COPY_EMPTY || c->state == COPY_DECOMMITTED || c->state == COPY_FOREIGN;
}

/* What the two copies show: OK with *idx the record's copy, ENOENT for proven absence, EIO when
 * neither can be shown. A copy whose magic lost a bit it was programmed with (DAMAGED) may be a
 * committed record or a decommit that was cut; it never proves absence and never loses to an
 * older record. */
static int resolve(const copy_t c[2], unsigned *idx)
{
	if (c[0].state == COPY_IO || c[1].state == COPY_IO) {
		return OD_HAL_NVS_EIO;
	}
	/* A committed copy whose replace of the other began and never finished is the record,
	 * whatever the other shows: its erase or program was cut, and an interrupted erase leaves
	 * bits that can read as anything but a consistent copy. A replace that did commit shows as
	 * a second committed copy with a higher sequence. */
	for (unsigned v = 0u; v < 2u; ++v) {
		if (c[v].state == COPY_VALID && c[v].replacing && c[v ^ 1u].state != COPY_VALID) {
			*idx = v;
			return OD_HAL_NVS_OK;
		}
	}
	if (c[0].state == COPY_CORRUPT || c[1].state == COPY_CORRUPT) {
		return OD_HAL_NVS_EIO;
	}
	if (c[0].state == COPY_VALID && c[1].state == COPY_VALID) {
		if (c[0].seq == c[1].seq) {
			return OD_HAL_NVS_EIO;
		}
		*idx = c[1].seq > c[0].seq ? 1u : 0u;
		return OD_HAL_NVS_OK;
	}
	for (unsigned v = 0u; v < 2u; ++v) {
		const copy_t *o = &c[v ^ 1u];
		if (c[v].state != COPY_VALID) {
			continue;
		}
		*idx = v;
		if ((o->state == COPY_DAMAGED || o->state == COPY_DECOMMITTED) && o->seq > c[v].seq) {
			return o->state == COPY_DAMAGED ? OD_HAL_NVS_EIO : OD_HAL_NVS_OK;
		}
		return OD_HAL_NVS_OK;
	}
	/* No committed copy: absence needs one copy erased or given up, and neither showing a
	 * trace of a commit. Foreign bytes in both copies prove nothing. */
	if (absent(&c[0]) && absent(&c[1]) &&
	    !(c[0].state == COPY_FOREIGN && c[1].state == COPY_FOREIGN)) {
		return OD_HAL_NVS_ENOENT;
	}
	return OD_HAL_NVS_EIO;
}

static int newest(const od_ab_media_t *m, copy_t c[2], unsigned *idx)
{
	if (!geometry_ok(m)) {
		return OD_HAL_NVS_EIO;
	}
	c[0] = inspect(m, 0u);
	c[1] = inspect(m, 1u);
	return resolve(c, idx);
}

int od_ab_size(const od_ab_media_t *m, uint32_t *len_out)
{
	copy_t c[2];
	unsigned i = 0u;
	const int rc = newest(m, c, &i);

	*len_out = rc == OD_HAL_NVS_OK ? c[i].len : 0u;
	return rc;
}

int od_ab_read(const od_ab_media_t *m, uint32_t offset, void *buf, uint32_t len)
{
	copy_t c[2];
	unsigned i = 0u;
	const int rc = newest(m, c, &i);

	if (rc != OD_HAL_NVS_OK) {
		return rc;
	}
	if (offset > c[i].len || len > c[i].len - offset) {
		return OD_HAL_NVS_E2BIG;
	}
	if (len == 0u) {
		return OD_HAL_NVS_OK;
	}
	return od_ab_flash_read(copy_base(m, i) + OD_AB_MARK_SIZE + offset, buf, len) == 0
	       ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

/* Marker, body, then length, sequence and check, then the magic alone. */
static bool program(const od_ab_media_t *m, unsigned index, const uint8_t *record, uint32_t len,
		    uint32_t seq)
{
	const uint32_t base = copy_base(m, index);
	const uint32_t whole = len - len % m->write_block;
	uint8_t tail[MAGIC_SIZE];
	uint8_t t[OD_AB_TRAILER_SIZE];

	if (od_ab_flash_write(base, s_mark, sizeof s_mark) != 0 ||
	    (whole != 0u && od_ab_flash_write(base + OD_AB_MARK_SIZE, record, whole) != 0)) {
		return false;
	}
	if (whole != len) {
		memset(tail, 0xFF, sizeof tail);
		memcpy(tail, record + whole, len - whole);
		if (od_ab_flash_write(base + OD_AB_MARK_SIZE + whole, tail, m->write_block) != 0) {
			return false;
		}
	}
	put32(t, len);
	put32(t + 4, seq);
	put32(t + CHECK_OFF, trailer_crc(od_config_store_crc32_update(0u, record, len), t));
	put32(t + MAGIC_OFF, OD_AB_MAGIC);
	return od_ab_flash_write(base + m->copy_size - OD_AB_TRAILER_SIZE, t, MAGIC_OFF) == 0 &&
	       od_ab_flash_write(base + m->copy_size - MAGIC_SIZE, t + MAGIC_OFF, MAGIC_SIZE) == 0;
}

/* Give a copy up: the magic to zero, then the check to zero. Once the magic program starts the
 * copy no longer reads as committed, and once the check is zero no erase cut part way can make it
 * consistent again. Each word is programmed at most twice per erase: a magic already cleared
 * (DECOMMITTED, DAMAGED) only has its check zeroed, and a copy that cannot read as a record
 * needs neither. */
static bool decommit(const od_ab_media_t *m, unsigned index, const copy_t *c)
{
	static const uint8_t zero[MAGIC_SIZE];
	const uint32_t trailer = copy_base(m, index) + m->copy_size - OD_AB_TRAILER_SIZE;

	if (c->state == COPY_EMPTY || c->state == COPY_FOREIGN) {
		return true;
	}
	return (c->state == COPY_DECOMMITTED || c->state == COPY_DAMAGED ||
		od_ab_flash_write(trailer + MAGIC_OFF, zero, MAGIC_SIZE) == 0) &&
	       od_ab_flash_write(trailer + CHECK_OFF, zero, MAGIC_SIZE) == 0;
}

/* Program one status word to zero. It lies outside the check, so it changes no copy's state. */
static bool status_word(const od_ab_media_t *m, unsigned index, uint32_t off)
{
	static const uint8_t zero[4];

	return od_ab_flash_write(copy_base(m, index) + m->copy_size - STATUS_OFF + off, zero,
				 sizeof zero) == 0;
}

/* Which copy a replace may overwrite when neither is committed: bytes that prove nothing
 * first, then proof of absence, then a copy that may hold a damaged record. */
static unsigned rank(const copy_t *c)
{
	return c->state == COPY_FOREIGN ? 0u
	       : c->state == COPY_EMPTY || c->state == COPY_DECOMMITTED ? 1u : 2u;
}

static bool consistent(const copy_t *c)
{
	return c->state == COPY_VALID || c->state == COPY_DECOMMITTED || c->state == COPY_DAMAGED;
}

int od_ab_write(const od_ab_media_t *m, const void *record, uint32_t len)
{
	copy_t c[2];
	unsigned i = 0u;
	unsigned dst;
	uint32_t seq = 0u;

	if (!geometry_ok(m) || (record == NULL && len != 0u)) {
		return OD_HAL_NVS_EIO;
	}
	if (len > od_ab_capacity(m)) {
		return OD_HAL_NVS_E2BIG;
	}
	c[0] = inspect(m, 0u);
	c[1] = inspect(m, 1u);
	if (c[0].state == COPY_IO || c[1].state == COPY_IO) {
		return OD_HAL_NVS_EIO;
	}
	/* Never the newest committed copy. */
	if (c[0].state == COPY_VALID && c[1].state == COPY_VALID) {
		dst = c[0].seq < c[1].seq ? 0u : 1u;
	} else if (c[0].state == COPY_VALID || c[1].state == COPY_VALID) {
		dst = c[0].state == COPY_VALID ? 1u : 0u;
	} else {
		dst = rank(&c[1]) < rank(&c[0]) ? 1u : 0u;
	}
	for (unsigned k = 0u; k < 2u; ++k) {
		if (consistent(&c[k]) && c[k].seq > seq) {
			seq = c[k].seq;
		}
	}
	if (++seq == 0u) {
		return OD_HAL_NVS_EIO;
	}
	/* The committed copy kept says a replace of its peer has begun before the peer is touched,
	 * and that it finished only once the new record reads back. */
	const unsigned kept = dst ^ 1u;
	const bool guard = c[kept].state == COPY_VALID;
	if (guard && !c[kept].pending && !status_word(m, kept, 0u)) {
		return OD_HAL_NVS_EIO;
	}
	if (!decommit(m, dst, &c[dst]) || od_ab_flash_erase(copy_base(m, dst), m->copy_size) != 0) {
		return OD_HAL_NVS_EIO;
	}
	const copy_t written = { COPY_VALID, len, seq, true, false, false };
	if (!program(m, dst, record, len, seq)) {
		/* A failure after the trailer landed would otherwise leave the record readable. */
		(void)decommit(m, dst, &written);
		return OD_HAL_NVS_EIO;
	}
	/* A corrupt other copy would keep the object unreadable beside the new one. */
	if (c[dst ^ 1u].state == COPY_CORRUPT) {
		(void)decommit(m, dst ^ 1u, &c[dst ^ 1u]);
	}
	/* Readable as the newest, or the new copy is given up again, so a later read returns what
	 * this failure reports: the previous record, or none. */
	if (newest(m, c, &i) != OD_HAL_NVS_OK || i != dst || c[i].len != len || c[i].seq != seq) {
		(void)decommit(m, dst, &written);
		return OD_HAL_NVS_EIO;
	}
	/* Committed either way: the new copy outranks the kept one by sequence. */
	if (guard) {
		(void)status_word(m, kept, DONE_OFF);
	}
	return OD_HAL_NVS_OK;
}

int od_ab_erase(const od_ab_media_t *m)
{
	copy_t c[2];
	unsigned i = 0u;
	bool io;

	if (!geometry_ok(m)) {
		return OD_HAL_NVS_EIO;
	}
	const int rc = newest(m, c, &i);
	if (rc == OD_HAL_NVS_ENOENT) {
		return OD_HAL_NVS_OK;
	}
	if (c[0].state == COPY_IO || c[1].state == COPY_IO) {
		return OD_HAL_NVS_EIO;
	}
	/* Give up the copy not holding the record, then the record's, then erase both: a cut leaves
	 * the record, its absence or EIO, never an older record. */
	const unsigned last = rc == OD_HAL_NVS_OK ? i : 1u;
	if (!decommit(m, last ^ 1u, &c[last ^ 1u]) || !decommit(m, last, &c[last]) ||
	    od_ab_flash_erase(copy_base(m, last ^ 1u), m->copy_size) != 0 ||
	    od_ab_flash_erase(copy_base(m, last), m->copy_size) != 0) {
		return OD_HAL_NVS_EIO;
	}
	for (unsigned k = 0u; k < 2u; ++k) {
		if (!blank_from(m, k, 0u, &io)) {
			return OD_HAL_NVS_EIO;
		}
	}
	return OD_HAL_NVS_OK;
}

/* No marker and nothing consistent: bytes this format never wrote, or what an interrupted erase
 * left of a copy it had already given up (every path gives a copy up before erasing it). */
static bool residue(const copy_t *c)
{
	return !c->marked && (c->state == COPY_FOREIGN || c->state == COPY_CORRUPT ||
			      c->state == COPY_EMPTY);
}

int od_ab_prepare(const od_ab_media_t *m, bool *initialized)
{
	copy_t c[2];
	unsigned i = 0u;
	bool io;

	*initialized = false;
	const int rc = newest(m, c, &i);
	if (rc != OD_HAL_NVS_EIO || !residue(&c[0]) || !residue(&c[1])) {
		return rc;
	}
	for (unsigned k = 0u; k < 2u; ++k) {
		if (od_ab_flash_erase(copy_base(m, k), m->copy_size) != 0 || !blank_from(m, k, 0u, &io)) {
			return OD_HAL_NVS_EIO;
		}
	}
	*initialized = true;
	return OD_HAL_NVS_ENOENT;
}
