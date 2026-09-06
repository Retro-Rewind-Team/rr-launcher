#include "port_mapping.h"

#include "private_port.h"
#include "upnp.h"
#include "pcp_error_codes.h"
#include "util.h"

#include <sys/time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>

#define RR_PCP_PORT 5351
#define RR_PCP_MAP_OPCODE 1
#define RR_PCP_VERSION 2
#define RR_PCP_LIFETIME 43200u
#define RR_PCP_TIMEOUT_MS 1500u
#define RR_PCP_MAP_REQUEST_SIZE 60
#define RR_PCP_MAP_RESPONSE_MIN_SIZE 60
#define RR_PCP_RESULT_SUCCESS 0

/*
 * The router is free to grant a shorter lifetime than requested (RFC
 * 6887), and with no renewal mechanism running once the game boots
 * (the launcher process is replaced, not left running), a mapping
 * that's granted for only a minute or two is effectively useless for
 * an actual play session. Below this threshold, PCP is reported to
 * the user as "available" (with its actual granted lifetime) but is
 * NOT used as the active mapping method - UPnP is used instead.
 */
#define RR_PCP_MIN_USABLE_LIFETIME_SEC RR_PCP_LIFETIME

static int s_last_pcp_result = -1;
static uint32_t s_last_pcp_lifetime;
static uint16_t s_last_external_port;
static uint32_t s_last_serno;
static rr_pcp_error_info_t s_last_pcp_error;
static bool s_have_pcp_error;
static char s_last_pcp_failure_reason[64];
static uint32_t s_last_upnp_lease_seconds;
static bool s_have_upnp_lease;

static uint16_t rr_pcp_read_u16(const unsigned char *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rr_pcp_read_u32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void rr_pcp_write_u16(unsigned char *p, uint16_t value)
{
    p[0] = (unsigned char)(value >> 8);
    p[1] = (unsigned char)(value & 0xff);
}

static void rr_pcp_write_u32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)(value >> 24);
    p[1] = (unsigned char)((value >> 16) & 0xff);
    p[2] = (unsigned char)((value >> 8) & 0xff);
    p[3] = (unsigned char)(value & 0xff);
}

static void rr_pcp_write_ipv4_mapped(unsigned char *dst, struct in_addr addr)
{
    memset(dst, 0, 16);
    dst[10] = 0xff;
    dst[11] = 0xff;
    memcpy(dst + 12, &addr.s_addr, sizeof(addr.s_addr));
}

static void rr_pcp_make_nonce(unsigned char nonce[12], uint16_t port,
                              struct in_addr local_ip)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);

    uint32_t state = (uint32_t)tv.tv_sec ^
                     (uint32_t)tv.tv_usec ^
                     (uint32_t)port ^
                     local_ip.s_addr ^
                     (uint32_t)(uintptr_t)nonce;

    if (state == 0)
        state = 0x9e3779b9u;

    for (int i = 0; i < 12; ++i)
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        nonce[i] = (unsigned char)(state & 0xffu);
    }
}

static bool rr_pcp_get_local_ip(int sock, struct in_addr *local_ip)
{
    if (sock < 0 || !local_ip)
        return false;

    struct sockaddr_in local_addr;
    socklen_t local_len = sizeof(local_addr);
    memset(&local_addr, 0, sizeof(local_addr));

    if (getsockname(sock, (struct sockaddr *)&local_addr, &local_len) < 0)
        return false;

    if (local_addr.sin_family != AF_INET || local_addr.sin_addr.s_addr == 0)
        return false;

    *local_ip = local_addr.sin_addr;
    return true;
}

static bool rr_pcp_delete_mapping(int sock,
                                    const struct sockaddr_in *server,
                                    uint16_t internal_port,
                                    uint16_t external_port,
                                    struct in_addr local_ip,
                                    const unsigned char nonce[12],
                                    const unsigned char external_address[16])
{
    unsigned char request[RR_PCP_MAP_REQUEST_SIZE];
    memset(request, 0, sizeof(request));

    request[0] = RR_PCP_VERSION;
    request[1] = RR_PCP_MAP_OPCODE;
    /* Lifetime 0 explicitly deletes the PCP mapping. */
    rr_pcp_write_u32(request + 4, 0);
    rr_pcp_write_ipv4_mapped(request + 8, local_ip);
    memcpy(request + 24, nonce, 12);
    request[36] = IPPROTO_UDP;
    rr_pcp_write_u16(request + 40, internal_port);
    rr_pcp_write_u16(request + 42, external_port);

    /* Use the external address returned by the router so the delete
       identifies the same mapping even when the router assigned a
       specific external address. */
    if (external_address)
        memcpy(request + 44, external_address, 16);

    if (sendto(sock, request, sizeof(request), 0,
               (const struct sockaddr *)server, sizeof(*server)) < 0)
    {
        return false;
    }

    unsigned int elapsed = 0;
    while (elapsed < RR_PCP_TIMEOUT_MS)
    {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);

        unsigned int remaining = RR_PCP_TIMEOUT_MS - elapsed;
        unsigned int wait_ms = remaining < 100 ? remaining : 100;

        struct timeval tv;
        tv.tv_sec = wait_ms / 1000;
        tv.tv_usec = (wait_ms % 1000) * 1000;

        int ready = select(sock + 1, &readfds, NULL, NULL, &tv);
        if (ready < 0)
            return false;

        if (ready == 0)
        {
            elapsed += wait_ms;
            continue;
        }

        unsigned char response[1100];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int received = recvfrom(sock, response, sizeof(response), 0,
                                (struct sockaddr *)&from, &from_len);

        if (received < RR_PCP_MAP_RESPONSE_MIN_SIZE)
        {
            elapsed += wait_ms;
            continue;
        }

        if (response[0] != RR_PCP_VERSION ||
            (response[1] & 0x7f) != RR_PCP_MAP_OPCODE ||
            (response[1] & 0x80) == 0)
        {
            elapsed += wait_ms;
            continue;
        }

        if (response[3] != RR_PCP_RESULT_SUCCESS)
            return false;

        if (memcmp(response + 24, nonce, 12) != 0)
        {
            elapsed += wait_ms;
            continue;
        }

        if (response[36] != IPPROTO_UDP ||
            rr_pcp_read_u16(response + 40) != internal_port ||
            rr_pcp_read_u16(response + 42) != external_port)
        {
            elapsed += wait_ms;
            continue;
        }

        return rr_pcp_read_u32(response + 4) == 0;
    }

    return false;
}

static bool rr_pcp_map(uint16_t port, const rr_upnp_device_t *device)
{
    struct in_addr local_ip;
    struct in_addr gateway;

    if (!device || !device->valid || device->host[0] == '\0')
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "UPnP discovery failed");
        return false;
    }

    if (inet_aton(device->host, &gateway) == 0)
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "bad gateway '%s'", device->host);
        return false;
    }

    /*
     * -1 means "no PCP result was ever received" (network failure,
     * timeout with zero responses, ...) - distinct from a real result
     * code of 0, which per RFC 6887 specifically means SUCCESS. Using
     * 0 as the initial value here would make a total timeout
     * indistinguishable from an actual success response.
     */
    s_last_pcp_result = -1;
    s_last_pcp_lifetime = 0;
    s_last_external_port = 0;
    s_have_pcp_error = false;
    s_last_pcp_failure_reason[0] = '\0';

    /*
     * Plain BSD-style socket(), matching upnp.c - not net_socket().
     * The rest of the app (curl, UPnP) already runs over the
     * WiiSockets-based BSD-compatible socket layer; net_socket() /
     * net_sendto() etc. are libogc's older, separate native socket
     * API. Mixing the two turned out to be the actual bug here:
     * net_socket() would "succeed", but net_sendto() on that socket
     * failed with EINVAL (-22) on both a real Wii and Dolphin - the
     * socket wasn't valid in the context the network stack was
     * actually brought up in.
     */
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "socket() failed (%d)", sock);
        return false;
    }

    /*
     * Get the Wii's active local IPv4 address directly from the socket.
     * This avoids libogc's if_config()/native network.h stack entirely.
     */
    struct sockaddr_in local_addr;
    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = htons(RR_PCP_PORT);
    local_addr.sin_addr = gateway;

    if (connect(sock, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "connect() failed");
        close(sock);
        return false;
    }

    if (!rr_pcp_get_local_ip(sock, &local_ip))
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "getsockname() failed");
        close(sock);
        return false;
    }

    struct sockaddr_in server;
    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_port = htons(RR_PCP_PORT);
    server.sin_addr = gateway;

    unsigned char request[RR_PCP_MAP_REQUEST_SIZE];
    memset(request, 0, sizeof(request));

    request[0] = RR_PCP_VERSION;
    request[1] = RR_PCP_MAP_OPCODE;
    rr_pcp_write_u32(request + 4, RR_PCP_LIFETIME);
    rr_pcp_write_ipv4_mapped(request + 8, local_ip);

    unsigned char nonce[12];
    rr_pcp_make_nonce(nonce, port, local_ip);
    memcpy(request + 24, nonce, sizeof(nonce));

    request[36] = IPPROTO_UDP;
    rr_pcp_write_u16(request + 40, port);

    /*
     * Suggested External Port: intentionally 0 ("no preference"),
     * NOT the same SERNO-derived value as the internal port above.
     *
     * Some German ISPs (1&1 VERSATEL among others) run CGNAT and only hand the
     * router a specific, dynamically-assigned external port range
     * (e.g. 11000-11999) to work with. If we insist on a specific
     * suggested port outside that range, the router/ISP may reject
     * the mapping outright instead of substituting one of its own.
     * Since MS19/MASTER don't assume external port == 22000+SERNO -
     * the actual assigned port is discovered separately via STUN and
     * reported to matchmaking - there's no reason to request a
     * specific external port here at all; let the router pick
     * whatever is actually available to it.
     */
    rr_pcp_write_u16(request + 42, 0);
    /* Suggested external address remains ::/0. */

    if (sendto(sock, request, sizeof(request), 0,
              (struct sockaddr *)&server, sizeof(server)) < 0)
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "sendto() failed");
        close(sock);
        return false;
    }

    unsigned int elapsed = 0;

    while (elapsed < RR_PCP_TIMEOUT_MS)
    {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);

        unsigned int remaining = RR_PCP_TIMEOUT_MS - elapsed;
        unsigned int wait_ms = remaining < 100 ? remaining : 100;

        struct timeval tv;
        tv.tv_sec = wait_ms / 1000;
        tv.tv_usec = (wait_ms % 1000) * 1000;

        int ready = select(sock + 1, &readfds, NULL, NULL, &tv);

        if (ready < 0)
        {
            snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                     "select() failed");
            close(sock);
            return false;
        }

        if (ready == 0)
        {
            elapsed += wait_ms;
            continue;
        }

        unsigned char response[1100];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int received = recvfrom(sock, response, sizeof(response), 0,
                               (struct sockaddr *)&from, &from_len);

        if (received < RR_PCP_MAP_RESPONSE_MIN_SIZE)
        {
            elapsed += wait_ms;
            continue;
        }

        if (response[0] != RR_PCP_VERSION ||
            (response[1] & 0x7f) != RR_PCP_MAP_OPCODE ||
            (response[1] & 0x80) == 0)
        {
            elapsed += wait_ms;
            continue;
        }

        /* Common response header: reserved byte + 8-bit result code. */
        s_last_pcp_result = (int)response[3];
        if (s_last_pcp_result != RR_PCP_RESULT_SUCCESS)
        {
            rr_pcp_error_lookup(s_last_pcp_result, &s_last_pcp_error);
            s_have_pcp_error = true;
            close(sock);
            return false;
        }

        /* Lifetime actually granted by the router - may be (and often
         * is) much shorter than RR_PCP_LIFETIME requested above. */
        s_last_pcp_lifetime = rr_pcp_read_u32(response + 4);

        if (memcmp(response + 24, nonce, sizeof(nonce)) != 0)
        {
            elapsed += wait_ms;
            continue;
        }

        if (response[36] != IPPROTO_UDP ||
            rr_pcp_read_u16(response + 40) != port)
        {
            elapsed += wait_ms;
            continue;
        }

        /* Any non-zero assigned external port means the mapping exists. */
        uint16_t external_port = rr_pcp_read_u16(response + 42);
        if (external_port == 0)
        {
            elapsed += wait_ms;
            continue;
        }

        s_last_external_port = external_port;

        /* A PCP lease shorter than the RR minimum must not remain active
           underneath the UPnP fallback. Delete the PCP mapping first so
           the router cannot keep enforcing its short PCP lifetime. */
        if (s_last_pcp_lifetime < RR_PCP_MIN_USABLE_LIFETIME_SEC)
        {
            /*
             * Give the router a short moment after the successful PCP MAP
             * response before immediately sending the PCP DELETE. This keeps
             * the MAP and DELETE from arriving back-to-back on router
             * implementations that need a little time to commit the mapping
             * state internally.
             */
            usleep(500000);

            if (!rr_pcp_delete_mapping(sock, &server, port, external_port,
                                       local_ip, nonce, response + 44))
            {
                snprintf(s_last_pcp_failure_reason,
                         sizeof(s_last_pcp_failure_reason),
                         "PCP mapping could not be deleted before UPnP IGD fallback");
            }

            /*
             * Give the router a moment to actually process the delete
             * before the caller immediately fires off an UPnP
             * AddPortMapping request. Some consumer router firmwares
             * share one internal NAT/port-forwarding table between
             * PCP and UPnP; issuing the UPnP request essentially
             * back-to-back with the PCP delete (both within the same
             * network round-trip) has been observed to occasionally
             * leave the router's table in an inconsistent state. This
             * costs a fraction of a second and is cheap insurance
             * against that.
             */
            usleep(500000);
        }

        close(sock);
        return true;
    }

    close(sock);

    if (s_last_pcp_failure_reason[0] == '\0')
    {
        snprintf(s_last_pcp_failure_reason, sizeof(s_last_pcp_failure_reason),
                 "sent, but no valid response within %ums", RR_PCP_TIMEOUT_MS);
    }

    return false;
}

bool rr_port_mapping_prepare_mkwii(uint16_t *port_out,
                                    rr_mapping_method_t *method_out)
{
    if (!port_out || !method_out)
        return false;

    *port_out = 0;
    *method_out = RR_MAPPING_NONE;
    s_last_serno = 0;
    s_have_upnp_lease = false;
    s_last_upnp_lease_seconds = 0;

    uint16_t port;
    if (!rr_get_mkwii_private_port_info(&port, &s_last_serno))
        return false;

    /* Keep the discovered private port available to callers even when
       neither PCP nor UPnP can create the mapping. */
    *port_out = port;

    /*
     * Use the already-proven SSDP/UPnP discovery to obtain the router's
     * gateway address. PCP then uses that address directly. The local IPv4
     * address is obtained from the PCP socket via getsockname(), so no
     * if_config() / native network.h stack is needed.
     */
    rr_upnp_device_t device;
    if (!rr_upnp_discover(&device, 3000) || !device.valid)
    {
        return false;
    }

    if (rr_pcp_map(port, &device))
    {
        /*
         * If the router grants the requested lifetime, keep the PCP mapping
         * even when the assigned external port differs from the private port.
         * The actual external port returned by PCP is the port that matters.
         */
        if (s_last_pcp_lifetime >= RR_PCP_MIN_USABLE_LIFETIME_SEC)
        {
            /* Keep port_out as the Wii/MKWii private port. The actual
               external port is exposed separately via
               rr_port_mapping_last_external_port(). */
            *port_out = port;
            *method_out = RR_MAPPING_PCP;
            return true;
        }

        /*
         * PCP succeeded, but the lease is too short for RR. If the router
         * selected a different external port, try to establish the same
         * external port via UPnP so the mapping can use a longer lease.
         * Otherwise retain the normal private==external UPnP request.
         *
         * We deliberately do the UPnP discovery here instead of calling
         * rr_upnp_prepare_mkwii_mapping(), because that helper always asks
         * UPnP for the private port as the external port too.
         */
        uint16_t upnp_external_port = s_last_external_port;
        if (upnp_external_port == 0)
            upnp_external_port = port;

        if (rr_upnp_add_udp_mapping(
                &device,
                upnp_external_port,
                port,
                "Retro Rewind Launcher",
                RR_PCP_LIFETIME))
        {
            /* port_out is always the private MKWii port; the assigned
               external port is kept in s_last_external_port. */
            *port_out = port;
            s_last_external_port = upnp_external_port;
            *method_out = RR_MAPPING_UPNP;
            s_have_upnp_lease = rr_upnp_get_lease_duration(
                &device, upnp_external_port, &s_last_upnp_lease_seconds);
            return true;
        }

        /*
         * Fall through to the normal UPnP path below. This is useful when
         * PCP assigned a port that UPnP cannot reuse (for example because
         * the router keeps the PCP mapping reserved independently).
         */
    }

    /* PCP unavailable/unsupported, or the PCP-selected-port UPnP attempt
       failed: reuse the already-discovered UPnP device for the normal
       private==external fallback mapping. */
    if (rr_upnp_add_udp_mapping(
            &device,
            port,
            port,
            "Retro Rewind Launcher",
            RR_PCP_LIFETIME))
    {
        *port_out = port;
        s_last_external_port = port;
        *method_out = RR_MAPPING_UPNP;
        s_have_upnp_lease = rr_upnp_get_lease_duration(
            &device, port, &s_last_upnp_lease_seconds);
        return true;
    }

    return false;
}

const char *rr_port_mapping_method_name(rr_mapping_method_t method)
{
    switch (method)
    {
        case RR_MAPPING_PCP:
            return "PCP";
        case RR_MAPPING_UPNP:
            return "UPnP IGD";
        default:
            return "None";
    }
}

int rr_port_mapping_last_pcp_result(void)
{
    return s_last_pcp_result;
}

/*
 * Lifetime (in seconds) the router actually granted for the last
 * successful PCP mapping, or 0 if PCP hasn't succeeded (yet). Compare
 * against RR_PCP_MIN_USABLE_LIFETIME_SEC to see why PCP may have been
 * skipped in favor of UPnP even though the router supports it.
 */
uint32_t rr_port_mapping_last_pcp_lifetime(void)
{
    return s_last_pcp_lifetime;
}

uint32_t rr_port_mapping_min_usable_pcp_lifetime(void)
{
    return RR_PCP_MIN_USABLE_LIFETIME_SEC;
}

uint16_t rr_port_mapping_last_external_port(void)
{
    return s_last_external_port;
}

const rr_pcp_error_info_t *rr_port_mapping_last_pcp_error(void)
{
    return s_have_pcp_error ? &s_last_pcp_error : NULL;
}

/*
 * A short, readable reason PCP never even got a valid result
 * (result code -1, i.e. "no response"), or an empty string if PCP
 * hasn't been attempted or actually got a result code. Useful when
 * PCP fails before a single packet is even sent - which never shows
 * up in a network capture.
 */
const char *rr_port_mapping_last_pcp_failure_reason(void)
{
    return s_last_pcp_failure_reason;
}

/*
 * Lease duration (seconds) the router reported via
 * GetSpecificPortMappingEntry for the last successful UPnP mapping,
 * or 0 if that verification couldn't be done (e.g. the router doesn't
 * support the query). Not every router is trustworthy here - some
 * just echo back what was requested - but a value far short of what
 * was requested (RR_PCP_LIFETIME) is still a useful warning sign.
 */
bool rr_port_mapping_last_upnp_lease(uint32_t *lease_seconds_out)
{
    if (!s_have_upnp_lease || !lease_seconds_out)
        return false;

    *lease_seconds_out = s_last_upnp_lease_seconds;
    return true;
}

uint32_t rr_port_mapping_last_serno(void)
{
    return s_last_serno;
}
