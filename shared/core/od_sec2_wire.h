/* od_sec2_wire.h -- the SEC2 wire values (docs/SECURITY_V2.md, revision 2).
 *
 * They are canonical since opendisplay-protocol 2.8 / structs 2.12 (opcodes, sub-opcodes,
 * OD_SEC_ERR_* SECTION 4h, sealed record SECTION 10, READ_IDENT flags 3-6, SecurityConfig
 * flag bit 6, MSD status bit names). This header only pulls both in, so the files that include
 * it keep working.
 */
#ifndef OD_SEC2_WIRE_H
#define OD_SEC2_WIRE_H

#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

/* Values SECURITY_V2 defines (sections 3.2, 3.4, 4.4, 6.1) that the canonical header does not
 * carry yet. Guarded, so the header sync that brings them replaces these without a
 * redefinition. */
#ifndef OD_GATE_CLAIM_FIRST
#define OD_GATE_CLAIM_FIRST            0xFCu   /* refused: this unclaimed device takes no update now */
#endif
#ifndef OD_GATE_QUARANTINED
#define OD_GATE_QUARANTINED            0xFBu   /* refused: a claim-mode session just ended unclaimed */
#endif
#ifndef OD_SEC_ERR_ACCEPT_PENDING
#define OD_SEC_ERR_ACCEPT_PENDING      0x10u   /* CONFIRM verified: hold a button, then repeat it */
#endif
#ifndef OD_SEC2_DFLAG_HOLD
#define OD_SEC2_DFLAG_HOLD             0x10u   /* the button claim: armed, or this session's kind */
#endif

#endif /* OD_SEC2_WIRE_H */
