#pragma once

#include "kova/runtime/rt_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kova_net_egress_policy {
    kova_scoped_slot_t slot;
    const struct kova_net_egress_policy* outer;
    struct kova_net_egress_rule* rules;
    size_t count;
} kova_net_egress_policy_t;

/* Copies the allowlist into an execution-local scope. Entries accept DNS names,
 * *.suffix, IP literals, CIDRs, and localhost (loopback). Append :port to
 * constrain the port, using brackets for IPv6, e.g. [::1]:443. An empty list
 * denies all egress. The first nonempty allowlist requires unrestricted
 * egress. Nested allowlists intersect with their outer policies.
 * Failure leaves the scope inactive. Pop in LIFO order. */
bool kova_net_egress_push_allowlist(kova_net_egress_policy_t* policy,
                                   const char* const* entries, size_t count);
void kova_net_egress_pop(kova_net_egress_policy_t* policy);
/* Checks a name or literal without resolving it. Socket paths also enforce
 * every scope against the actual destination selected by the resolver. */
bool kova_net_egress_check(const char* host, int64_t port);

/* Numeric IPv4/IPv6 addresses in resolver order, separated by newlines.
 * Returns a Kova-runtime string, or "" on failure or cancellation. */
const char* kova_net_resolve_host(const char* host, int64_t port);

/* Bind accepts port zero and creates an IPv6-only socket for IPv6 addresses.
 * Numeric binds need listen authority. Hostname lookup also needs egress
 * authority for the name and port.
 * Close with kova_tcp_close or kova_udp_close, including after reactor waits. */
int64_t kova_tcp_listen_addr(const char* host, int64_t port);
int64_t kova_tcp_connect_addr(const char* host, int64_t port);
int64_t kova_udp_bind_addr(const char* host, int64_t port);
int64_t kova_net_local_port(int64_t fd);
int64_t kova_udp_send_to_addr(int64_t fd, const char* host, int64_t port,
                              const char* data, int64_t length);

/* One available stream chunk per call. The caller retains the Bytes handle
 * and serializes mutations while the operation is parked on the reactor. */
int64_t kova_net_send_buffer(int64_t fd, int64_t buffer);
int64_t kova_net_recv_buffer(int64_t fd, int64_t buffer);

#ifdef __cplusplus
}
#endif
