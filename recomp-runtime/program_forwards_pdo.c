/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ReplicantDragoon — Panzer Dragoon Orta (USA, XDK 4928) manual function forwards.
 *
 * The static lifter (tools/xboxrecomp) omits bodies for addresses listed in
 * tools/pdo-usa/manual_functions.json and routes indirect calls through
 * recomp_lookup_manual(). Any manual forward stub defined here invokes the
 * bound native runtime adapter (D3D8 4928, DSound 4928, XAPILIB 4928, CRI
 * Sofdec, or cooperative fiber primitives).
 */
#include "program_manual.h"
#include "stop_report.h"

#include <inttypes.h>

void recomp_program_manual_call(uint32_t guest_address)
{
    RecompFunction function = recomp_lookup_manual(guest_address);

    if (function == NULL) {
        recomp_stop(2, "manual-unbound:0x%08" PRIx32, guest_address);
        return;
    }
    function();
}

#if defined(RECOMP_PDO_USA_BINDINGS) && !defined(_MSC_VER)
#define PDO_WEAK_STUB(sym, addr) \
    __attribute__((weak)) void sym(void) { recomp_program_manual_call(addr); }

/* Weak fallback stubs for legacy DOA3/DOAXBV adapter symbol references when
 * linking against Panzer Dragoon Orta (USA, XDK 4928) lifted chunks. If PDO
 * defines a real lifted function at any of these addresses, the strong symbol
 * from recomp_XXXX.c overrides the weak stub automatically. */
PDO_WEAK_STUB(sub_0001B340, 0x0001b340u)
PDO_WEAK_STUB(sub_0006AFD0, 0x0006afd0u)
PDO_WEAK_STUB(sub_000B8F70, 0x000b8f70u)
PDO_WEAK_STUB(sub_000B9790, 0x000b9790u)
PDO_WEAK_STUB(sub_000E8100, 0x000e8100u)
PDO_WEAK_STUB(sub_0011F250, 0x0011f250u)
PDO_WEAK_STUB(sub_0018145F, 0x0018145fu)
PDO_WEAK_STUB(sub_001877D0, 0x001877d0u)
PDO_WEAK_STUB(sub_00187B30, 0x00187b30u)
PDO_WEAK_STUB(sub_00187E40, 0x00187e40u)
PDO_WEAK_STUB(sub_001880D0, 0x001880d0u)
PDO_WEAK_STUB(sub_00188210, 0x00188210u)
PDO_WEAK_STUB(sub_00188590, 0x00188590u)
PDO_WEAK_STUB(sub_00189970, 0x00189970u)
PDO_WEAK_STUB(sub_0018D270, 0x0018d270u)
PDO_WEAK_STUB(sub_00193E30, 0x00193e30u)
PDO_WEAK_STUB(sub_00193E50, 0x00193e50u)
PDO_WEAK_STUB(sub_00198320, 0x00198320u)
PDO_WEAK_STUB(sub_001E38F0, 0x001e38f0u)
PDO_WEAK_STUB(sub_001E7750, 0x001e7750u)
PDO_WEAK_STUB(sub_001E78B0, 0x001e78b0u)
PDO_WEAK_STUB(sub_001E8090, 0x001e8090u)
PDO_WEAK_STUB(sub_001F84B0, 0x001f84b0u)
PDO_WEAK_STUB(sub_001F8FD8, 0x001f8fd8u)
PDO_WEAK_STUB(sub_001F8FFC, 0x001f8ffcu)
PDO_WEAK_STUB(sub_001F9014, 0x001f9014u)
PDO_WEAK_STUB(sub_001F9058, 0x001f9058u)
PDO_WEAK_STUB(sub_001F9074, 0x001f9074u)
PDO_WEAK_STUB(sub_001F9094, 0x001f9094u)
PDO_WEAK_STUB(sub_001F9767, 0x001f9767u)
PDO_WEAK_STUB(sub_001F9E5E, 0x001f9e5eu)
PDO_WEAK_STUB(sub_001FB265, 0x001fb265u)
PDO_WEAK_STUB(sub_001FB36B, 0x001fb36bu)
PDO_WEAK_STUB(sub_001FB4C2, 0x001fb4c2u)
PDO_WEAK_STUB(sub_001FB645, 0x001fb645u)
PDO_WEAK_STUB(sub_001FB7F5, 0x001fb7f5u)
#undef PDO_WEAK_STUB
#endif
