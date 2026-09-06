#ifndef RR_PORT_MAPPING_H
#define RR_PORT_MAPPING_H

#include <stdint.h>
#include <stdbool.h>

#include "pcp_error_codes.h"

typedef enum {
    RR_MAPPING_NONE,
    RR_MAPPING_PCP,
    RR_MAPPING_UPNP
} rr_mapping_method_t;

bool rr_port_mapping_prepare_mkwii(uint16_t *port_out,
                                   rr_mapping_method_t *method_out);
const char *rr_port_mapping_method_name(rr_mapping_method_t method);
int rr_port_mapping_last_pcp_result(void);

/*
 * Lifetime (seconds) the router granted for the last successful PCP
 * mapping, or 0 if PCP hasn't succeeded. If this is below the
 * threshold the launcher requires to trust PCP for an entire play
 * session, PCP was reported as "available" but UPnP was used for the
 * actual mapping instead - see rr_port_mapping_method_name().
 */
uint32_t rr_port_mapping_last_pcp_lifetime(void);

/* External port used by the last successful active mapping (PCP or UPnP),
 * or 0 if no mapping is currently recorded. */
uint16_t rr_port_mapping_last_external_port(void);

/* The threshold rr_port_mapping_last_pcp_lifetime() is compared
 * against to decide whether PCP is trusted for the actual mapping. */
uint32_t rr_port_mapping_min_usable_pcp_lifetime(void);

/*
 * Returns details for the last PCP failure (looked up from
 * pcp_error_codes.json/.bin), or NULL if PCP hasn't failed with a
 * result code yet (e.g. it succeeded, or no response was ever
 * received at all).
 */
const rr_pcp_error_info_t *rr_port_mapping_last_pcp_error(void);

/*
 * Short reason PCP never got any result at all (result code -1, "no
 * response") - e.g. couldn't resolve the gateway, or a socket call
 * failed. Empty string if PCP hasn't been attempted or did get a
 * real result code. Useful on the Port Mapping Status screen when PCP
 * fails before ever sending a packet, which a network capture can't
 * show.
 */
const char *rr_port_mapping_last_pcp_failure_reason(void);

/*
 * Lease duration (seconds) the router reported for the last
 * successful UPnP mapping via GetSpecificPortMappingEntry. Returns
 * false if that couldn't be verified (e.g. the router doesn't support
 * the query) - in that case, whether the full requested lease was
 * actually honored remains unknown.
 */
bool rr_port_mapping_last_upnp_lease(uint32_t *lease_seconds_out);

uint32_t rr_port_mapping_last_serno(void);

#endif
