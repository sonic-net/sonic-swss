#pragma once

#include "saitypes.h"

/*
 * Test-only: libsaivs handles SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE by
 * running real `tc qdisc ... ingress` on a tap, which fails in UT (no taps).
 * PortSampleSaiGuard RAII-swaps sai_port_api to emulate the INGRESS sample
 * attrs in memory and delegates everything else to the real libsaivs.
 */
namespace mirror_sample_port_wrap_ut
{
    // Test-only fault injection: when set, the wrapped set_port_attribute
    // returns SAI_STATUS_FAILURE for the matching attribute so the error/rollback
    // paths in mirrororch can be exercised. Reset by install()/uninstall().
    extern bool g_fail_mirror_session_set;
    // Like g_fail_mirror_session_set, but only for SAI_PORT_ATTR_EGRESS_SAMPLE_MIRROR_SESSION,
    // so the ingress bind succeeds and only the egress bind of a BOTH session fails.
    extern bool g_fail_egress_mirror_session_set;
    // Port-scoped variants: when not SAI_NULL_OBJECT_ID, mirror-session sets on
    // that one port OID fail for the given direction only, so a later port (or
    // LAG member) can fail after earlier ones succeeded. They cover both the
    // sampled attributes (SAMPLE_MIRROR_SESSION, fails with SAI_STATUS_FAILURE)
    // and the full attributes ({INGRESS,EGRESS}_MIRROR_SESSION, fails with the
    // retryable SAI_STATUS_INSUFFICIENT_RESOURCES). The full attributes are
    // emulated in memory while the guard is installed.
    extern sai_object_id_t g_fail_ingress_mirror_session_port_id;
    extern sai_object_id_t g_fail_egress_mirror_session_port_id;
    extern bool g_fail_samplepacket_enable_set;
    // Fault injection for the sai_samplepacket_api: fail create/remove so the
    // samplepacket create/remove error paths in mirrororch can be exercised.
    extern bool g_fail_samplepacket_create;
    extern bool g_fail_samplepacket_remove;

    void install();
    void uninstall();

    struct PortSampleSaiGuard
    {
        PortSampleSaiGuard() { install(); }
        ~PortSampleSaiGuard() { uninstall(); }

        PortSampleSaiGuard(const PortSampleSaiGuard&) = delete;
        PortSampleSaiGuard& operator=(const PortSampleSaiGuard&) = delete;
    };
}
