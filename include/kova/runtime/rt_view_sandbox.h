#pragma once
#include "kova/runtime/rt_ed25519.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { KOVA_VPKG_VERSION = 1, KOVA_VPKG_KEY_ID_SIZE = 8, KOVA_VPKG_HEADER_SIZE = 85, }; typedef enum { KOVA_VPKG_OK = 0,
KOVA_VPKG_ERR_FORMAT, KOVA_VPKG_ERR_UNTRUSTED_KEY, KOVA_VPKG_ERR_BAD_SIG, } KovaViewPackageStatus; typedef struct {
uint8_t key_id[KOVA_VPKG_KEY_ID_SIZE]; uint8_t public_key[KOVA_ED25519_PUBLIC_KEY_SIZE]; } KovaViewTrustedRoot; typedef struct {
const uint8_t* manifest; size_t manifest_len; const uint8_t* payload; size_t payload_len; } KovaViewPackage;
KovaViewPackageStatus kova_kviewpkg_verify(const uint8_t* pkg_bytes, size_t pkg_len, const KovaViewTrustedRoot* trusted_root_pubkeys,
size_t root_count, KovaViewPackage* out_view); enum { KOVA_VIEW_DEFAULT_MAX_NODES = 200000, KOVA_VIEW_DEFAULT_MAX_DEPTH = 1024,
KOVA_VIEW_DEFAULT_MAX_EVENT_STEPS = 100000, }; typedef enum { KOVA_VBUDGET_OK = 0, KOVA_VBUDGET_NODE_LIMIT, KOVA_VBUDGET_DEPTH_LIMIT,
KOVA_VBUDGET_STEP_LIMIT, KOVA_VBUDGET_EGRESS_DENIED, } KovaViewBudgetStatus; typedef struct { uint32_t max_view_nodes;
uint32_t live_view_nodes; uint32_t max_view_depth; uint32_t current_depth; uint32_t max_event_steps; uint32_t event_steps_used;
const char* const* allowed_egress_hosts; size_t allowed_egress_host_count; } KovaViewBudget;
void kova_view_budget_init(KovaViewBudget* budget, const char* const* allowed_egress_hosts, size_t host_count);
void kova_view_budget_begin_event(KovaViewBudget* budget); KovaViewBudgetStatus kova_view_budget_alloc_node(KovaViewBudget* budget);
KovaViewBudgetStatus kova_view_budget_free_node(KovaViewBudget* budget);
KovaViewBudgetStatus kova_view_budget_enter_depth(KovaViewBudget* budget);
KovaViewBudgetStatus kova_view_budget_leave_depth(KovaViewBudget* budget);
KovaViewBudgetStatus kova_view_budget_charge_steps(KovaViewBudget* budget, uint64_t steps);
KovaViewBudgetStatus kova_view_sandbox_check_egress(const KovaViewBudget* budget, const char* url);
#ifdef __cplusplus
}
#endif
