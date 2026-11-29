/**
 * @file net.c
 * @brief Network subsystem translation unit assembled from private layers.
 *
 * The implementation fragments share private state and static helpers, so
 * they intentionally compile as one translation unit while living in
 * separately reviewable files under src/net/stack/.
 */

#include "stack/core.inc"
#include "stack/ipv4_config.inc"
#include "stack/tcp.inc"
#include "stack/udp_http.inc"
#include "stack/listen.inc"
