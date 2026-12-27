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

/* D3D8 4928 (Panzer Dragoon Orta USA) CDevice::KickOff & CMiniport::* forwards. */
void sub_002B2F10(void) { recomp_program_manual_call(0x002b2f10u); }
void sub_002B687D(void) { recomp_program_manual_call(0x002b687du); }
void sub_002B62F3(void) { recomp_program_manual_call(0x002b62f3u); }
void sub_002B6356(void) { recomp_program_manual_call(0x002b6356u); }
void sub_002B656B(void) { recomp_program_manual_call(0x002b656bu); }
void sub_002B663A(void) { recomp_program_manual_call(0x002b663au); }
void sub_002B6C8F(void) { recomp_program_manual_call(0x002b6c8fu); }
void sub_002B69DF(void) { recomp_program_manual_call(0x002b69dfu); }
void sub_002B6BCD(void) { recomp_program_manual_call(0x002b6bcdu); }

/* D3D8 4928 Frame (Clear, Swap, BlockUntilVerticalBlank, SetGammaRamp). */
void sub_002B53F0(void) { recomp_program_manual_call(0x002b53f0u); }
void sub_002BAFC0(void) { recomp_program_manual_call(0x002bafc0u); }
void sub_002ADCB0(void) { recomp_program_manual_call(0x002adcb0u); }
void sub_002AD9E0(void) { recomp_program_manual_call(0x002ad9e0u); }

/* D3D8 4928 Draw, Texture, Stream, VertexShader, Tile & RenderState forwards. */
void sub_002AF010(void) { recomp_program_manual_call(0x002af010u); }
void sub_002AF170(void) { recomp_program_manual_call(0x002af170u); }
void sub_002AF2B0(void) { recomp_program_manual_call(0x002af2b0u); }
void sub_002AF350(void) { recomp_program_manual_call(0x002af350u); }
void sub_002AF5C0(void) { recomp_program_manual_call(0x002af5c0u); }
void sub_002AF600(void) { recomp_program_manual_call(0x002af600u); }
void sub_002AF660(void) { recomp_program_manual_call(0x002af660u); }
void sub_002AF6A0(void) { recomp_program_manual_call(0x002af6a0u); }
void sub_002AE810(void) { recomp_program_manual_call(0x002ae810u); }
void sub_002AE9C0(void) { recomp_program_manual_call(0x002ae9c0u); }
void sub_002B19A0(void) { recomp_program_manual_call(0x002b19a0u); }
void sub_002B1D70(void) { recomp_program_manual_call(0x002b1d70u); }
void sub_002AEA90(void) { recomp_program_manual_call(0x002aea90u); }
void sub_002AF710(void) { recomp_program_manual_call(0x002af710u); }
void sub_002AFA10(void) { recomp_program_manual_call(0x002afa10u); }
void sub_002AFAE0(void) { recomp_program_manual_call(0x002afae0u); }
void sub_002AFB90(void) { recomp_program_manual_call(0x002afb90u); }
void sub_002AFBD0(void) { recomp_program_manual_call(0x002afbd0u); }
void sub_002AFE00(void) { recomp_program_manual_call(0x002afe00u); }
void sub_002B0B20(void) { recomp_program_manual_call(0x002b0b20u); }
void sub_002B0BB0(void) { recomp_program_manual_call(0x002b0bb0u); }
void sub_002B0C40(void) { recomp_program_manual_call(0x002b0c40u); }
void sub_002B0EA0(void) { recomp_program_manual_call(0x002b0ea0u); }

/* XAPILIB 4928 XPP XInput forwards. */
void sub_003068D4(void) { recomp_program_manual_call(0x003068d4u); }
void sub_003075AF(void) { recomp_program_manual_call(0x003075afu); }
void sub_003075B4(void) { recomp_program_manual_call(0x003075b4u); }
void sub_0030C55D(void) { recomp_program_manual_call(0x0030c55du); }
void sub_0030C5B3(void) { recomp_program_manual_call(0x0030c5b3u); }
void sub_0030C5BF(void) { recomp_program_manual_call(0x0030c5bfu); }
void sub_0030C79D(void) { recomp_program_manual_call(0x0030c79du); }
void sub_0030C809(void) { recomp_program_manual_call(0x0030c809u); }
void sub_0030C83C(void) { recomp_program_manual_call(0x0030c83cu); }

/* DirectSound 4928 API forwards. */
void sub_002C49ED(void) { recomp_program_manual_call(0x002c49edu); }
void sub_002C26A5(void) { recomp_program_manual_call(0x002c26a5u); }
void sub_002C12DA(void) { recomp_program_manual_call(0x002c12dau); }
void sub_002C1273(void) { recomp_program_manual_call(0x002c1273u); }
void sub_002C12A9(void) { recomp_program_manual_call(0x002c12a9u); }
void sub_002C242A(void) { recomp_program_manual_call(0x002c242au); }
void sub_002C2446(void) { recomp_program_manual_call(0x002c2446u); }
void sub_002C446F(void) { recomp_program_manual_call(0x002c446fu); }
void sub_002C44C8(void) { recomp_program_manual_call(0x002c44c8u); }
void sub_002C379E(void) { recomp_program_manual_call(0x002c379eu); }
void sub_002C44FD(void) { recomp_program_manual_call(0x002c44fdu); }
void sub_002C4833(void) { recomp_program_manual_call(0x002c4833u); }
void sub_002C12C4(void) { recomp_program_manual_call(0x002c12c4u); }
void sub_002C24BE(void) { recomp_program_manual_call(0x002c24beu); }
void sub_002C2566(void) { recomp_program_manual_call(0x002c2566u); }
void sub_002C388F(void) { recomp_program_manual_call(0x002c388fu); }
void sub_002C38D3(void) { recomp_program_manual_call(0x002c38d3u); }
void sub_002C3908(void) { recomp_program_manual_call(0x002c3908u); }
void sub_002C25DA(void) { recomp_program_manual_call(0x002c25dau); }
void sub_002C25FA(void) { recomp_program_manual_call(0x002c25fau); }
void sub_002C2616(void) { recomp_program_manual_call(0x002c2616u); }
void sub_002C2636(void) { recomp_program_manual_call(0x002c2636u); }
void sub_002C2652(void) { recomp_program_manual_call(0x002c2652u); }
void sub_002C37B6(void) { recomp_program_manual_call(0x002c37b6u); }
void sub_002C254A(void) { recomp_program_manual_call(0x002c254au); }
void sub_002C2582(void) { recomp_program_manual_call(0x002c2582u); }
void sub_002C25A6(void) { recomp_program_manual_call(0x002c25a6u); }
void sub_002C451D(void) { recomp_program_manual_call(0x002c451du); }
void sub_002C252E(void) { recomp_program_manual_call(0x002c252eu); }
void sub_002C1278(void) { recomp_program_manual_call(0x002c1278u); }
void sub_002C127D(void) { recomp_program_manual_call(0x002c127du); }
void sub_002C1293(void) { recomp_program_manual_call(0x002c1293u); }
void sub_002C12AE(void) { recomp_program_manual_call(0x002c12aeu); }
void sub_002C240E(void) { recomp_program_manual_call(0x002c240eu); }
void sub_002C246D(void) { recomp_program_manual_call(0x002c246du); }
void sub_002C2494(void) { recomp_program_manual_call(0x002c2494u); }
void sub_002C24DA(void) { recomp_program_manual_call(0x002c24dau); }
void sub_002C24F6(void) { recomp_program_manual_call(0x002c24f6u); }
void sub_002C2512(void) { recomp_program_manual_call(0x002c2512u); }
void sub_002C25BE(void) { recomp_program_manual_call(0x002c25beu); }
void sub_002C2682(void) { recomp_program_manual_call(0x002c2682u); }
void sub_002C2687(void) { recomp_program_manual_call(0x002c2687u); }
void sub_002C268C(void) { recomp_program_manual_call(0x002c268cu); }
void sub_002C2691(void) { recomp_program_manual_call(0x002c2691u); }
void sub_002C2696(void) { recomp_program_manual_call(0x002c2696u); }
void sub_002C269B(void) { recomp_program_manual_call(0x002c269bu); }
void sub_002C26A0(void) { recomp_program_manual_call(0x002c26a0u); }
void sub_002C37D2(void) { recomp_program_manual_call(0x002c37d2u); }
void sub_002C37F2(void) { recomp_program_manual_call(0x002c37f2u); }
void sub_002C3816(void) { recomp_program_manual_call(0x002c3816u); }
void sub_002C384B(void) { recomp_program_manual_call(0x002c384bu); }
void sub_002C386B(void) { recomp_program_manual_call(0x002c386bu); }
void sub_002C38B3(void) { recomp_program_manual_call(0x002c38b3u); }
void sub_002C393D(void) { recomp_program_manual_call(0x002c393du); }
void sub_002C3961(void) { recomp_program_manual_call(0x002c3961u); }
void sub_002C3985(void) { recomp_program_manual_call(0x002c3985u); }
void sub_002C39A9(void) { recomp_program_manual_call(0x002c39a9u); }
void sub_002C39C9(void) { recomp_program_manual_call(0x002c39c9u); }
void sub_002C39CE(void) { recomp_program_manual_call(0x002c39ceu); }
void sub_002C39D3(void) { recomp_program_manual_call(0x002c39d3u); }
void sub_002C39D8(void) { recomp_program_manual_call(0x002c39d8u); }
void sub_002C3A01(void) { recomp_program_manual_call(0x002c3a01u); }
void sub_002C3A06(void) { recomp_program_manual_call(0x002c3a06u); }
void sub_002C3A1E(void) { recomp_program_manual_call(0x002c3a1eu); }
void sub_002C3A36(void) { recomp_program_manual_call(0x002c3a36u); }
void sub_002C3A3B(void) { recomp_program_manual_call(0x002c3a3bu); }
void sub_002C3A64(void) { recomp_program_manual_call(0x002c3a64u); }
void sub_002C3A8D(void) { recomp_program_manual_call(0x002c3a8du); }
void sub_002C3AA5(void) { recomp_program_manual_call(0x002c3aa5u); }
void sub_002C3ABD(void) { recomp_program_manual_call(0x002c3abdu); }
void sub_002C3AD5(void) { recomp_program_manual_call(0x002c3ad5u); }
void sub_002C43BD(void) { recomp_program_manual_call(0x002c43bdu); }
void sub_002C43DD(void) { recomp_program_manual_call(0x002c43ddu); }
void sub_002C4401(void) { recomp_program_manual_call(0x002c4401u); }
void sub_002C4425(void) { recomp_program_manual_call(0x002c4425u); }
void sub_002C44A4(void) { recomp_program_manual_call(0x002c44a4u); }
void sub_002C4A34(void) { recomp_program_manual_call(0x002c4a34u); }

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
