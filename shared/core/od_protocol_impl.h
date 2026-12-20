/* The protocol revision this firmware implements, as opposed to the revision of the vendored
 * headers in shared/protocol/, which may run ahead of it. READ_IDENT byte 2 and the ESP32 mDNS
 * "pv" TXT key both report it. Raise it in the PR that implements every MUST of the next minor
 * that applies to this firmware's features. */
#ifndef OD_PROTOCOL_IMPL_H
#define OD_PROTOCOL_IMPL_H

#define OD_IMPLEMENTED_PROTOCOL_MAJOR 2u
#define OD_IMPLEMENTED_PROTOCOL_MINOR 10u

#endif /* OD_PROTOCOL_IMPL_H */
