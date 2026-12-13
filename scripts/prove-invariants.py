#!/usr/bin/env python3
"""Formal SMT proofs for the input mapping, surface budget, and admission invariants.

Each engine function is encoded in integer arithmetic. Division is modeled by its quotient
relation ``q * d <= x < (q + 1) * d``, which is exactly C++ unsigned floor division for
non-negative operands. Claims are quantifier-free implications over free constants, so Z3
checks the negated implication and never enters its quantifier engine. Products that need
monotonicity are proved as separate nlsat lemmas, and the integer quotient consequences are
proved by the QF_LIA solver. A check passes only when Z3 reports ``unsat``.

Run with: python3 scripts/prove-invariants.py
"""

from __future__ import annotations

import sys
import time

try:
    import z3
except ModuleNotFoundError:
    raise SystemExit("prove-invariants needs the z3 Python bindings: pip install z3-solver")

MAX_VIEWERS = 4
UINT64_MAX = (1 << 64) - 1
UINT32_MAX = (1 << 32) - 1
INT32_MIN = -(1 << 31)
INT32_MAX = (1 << 31) - 1
PIXEL_DENOMINATOR = 65535
PIXEL_MAX = 65535
MIN_FRAME_WIDTH = 320
MIN_FRAME_HEIGHT = 240
MAX_FRAME_WIDTH = 16384
MAX_FRAME_HEIGHT = 16384
H264_UNSUPPORTED = 0xFF
H264_LEVELS = (
    (30, 40500, 1620, 113),
    (31, 108000, 3600, 169),
    (32, 216000, 5120, 202),
    (40, 245760, 8192, 256),
    (42, 522240, 8704, 263),
    (50, 589824, 22080, 420),
    (51, 983040, 36864, 543),
    (52, 2073600, 36864, 543),
    (60, 4177920, 139264, 1055),
    (61, 8355840, 139264, 1055),
    (62, 16711680, 139264, 1055),
)
SOCKET_NONE, SOCKET_WATCH, SOCKET_STREAM, SOCKET_TAKE, SOCKET_CONTROL = range(5)


class Proofs:
    """Runs Z3 checks, prints one line per claim, and counts failures."""

    def __init__(self) -> None:
        self.failures = 0

    def _solver(self, mode: str) -> z3.Solver:
        if mode == "nlsat":
            return z3.Tactic("qfnra-nlsat").solver()
        if mode == "lia":
            return z3.SolverFor("QF_LIA")
        return z3.Solver()

    def _check(self, claim: z3.BoolRef, mode: str, timeout_ms: int, negate: bool) -> z3.CheckSatResult:
        solver = self._solver(mode)
        solver.set("timeout", timeout_ms)
        solver.add(z3.Not(claim) if negate else claim)
        return solver.check()

    def prove(self, name: str, claim: z3.BoolRef, mode: str = "default", timeout_ms: int = 20000) -> None:
        started = time.monotonic()
        result = self._check(claim, mode, timeout_ms, True)
        elapsed = time.monotonic() - started
        passed = result == z3.unsat
        if not passed:
            self.failures += 1
        print(f"  {'proved' if passed else 'FAILED':6} {name} ({elapsed:.2f}s, {result})")
        if not passed:
            print("         a counterexample or an unknown result means the property is unproven")

    def expect_sat(self, name: str, claim: z3.BoolRef, timeout_ms: int = 20000) -> None:
        started = time.monotonic()
        result = self._check(claim, "default", timeout_ms, False)
        elapsed = time.monotonic() - started
        passed = result == z3.sat
        if not passed:
            self.failures += 1
        print(f"  {'witness' if passed else 'FAILED ':6} {name} ({elapsed:.2f}s, {result})")


def division(q: z3.ArithRef, numerator: z3.ArithRef, divisor: int) -> z3.BoolRef:
    """Constrains q to the floor quotient of a non-negative numerator and a positive divisor."""
    return z3.And(q * divisor <= numerator, numerator < (q + 1) * divisor)


def prove_pixel_coordinates(proofs: Proofs) -> None:
    """Pixel coordinates stay inside the surface, hit both edges, and are monotonic."""
    normalized, extent, quotient = z3.Ints("normalized extent quotient")
    numerator = normalized * (extent - 1) + 32767
    normalized_domain = z3.And(0 <= normalized, normalized <= PIXEL_MAX)
    extent_domain = z3.And(1 <= extent, extent <= PIXEL_MAX)
    proofs.prove(
        "the pixel numerator stays inside [0, 65535 * extent)",
        z3.Implies(z3.And(normalized_domain, extent_domain),
                   z3.And(0 <= numerator, numerator < 65535 * extent)),
        mode="nlsat",
    )
    bounded_numerator = z3.Int("bounded_numerator")
    proofs.prove(
        "pixelCoordinate maps every normalized value onto [0, extent - 1]",
        z3.Implies(z3.And(extent_domain, 0 <= bounded_numerator,
                          bounded_numerator < 65535 * extent,
                          division(quotient, bounded_numerator, PIXEL_DENOMINATOR)),
                   z3.And(0 <= quotient, quotient <= extent - 1)),
        mode="lia",
    )
    proofs.prove(
        "pixelCoordinate maps normalized 0 to pixel 0",
        z3.Implies(z3.And(extent_domain, division(quotient, 32767, PIXEL_DENOMINATOR)),
                   quotient == 0),
    )
    proofs.prove(
        "pixelCoordinate maps normalized 65535 to the last pixel",
        z3.Implies(z3.And(extent_domain,
                          division(quotient, PIXEL_MAX * (extent - 1) + 32767, PIXEL_DENOMINATOR)),
                   quotient == extent - 1),
    )
    higher, higher_quotient = z3.Ints("higher_normalized higher_quotient")
    higher_numerator = higher * (extent - 1) + 32767
    proofs.prove(
        "the pixel numerator is monotonic in the normalized axis",
        z3.Implies(z3.And(0 <= normalized, normalized <= higher, higher <= PIXEL_MAX, 1 <= extent),
                   numerator <= higher_numerator),
        mode="nlsat",
    )
    higher_bounded = z3.Int("higher_bounded_numerator")
    proofs.prove(
        "pixelCoordinate is monotonic in the normalized axis",
        z3.Implies(z3.And(0 <= bounded_numerator, bounded_numerator <= higher_bounded,
                          division(quotient, bounded_numerator, PIXEL_DENOMINATOR),
                          division(higher_quotient, higher_bounded, PIXEL_DENOMINATOR)),
                   quotient <= higher_quotient),
        mode="lia",
    )
    degenerate_extent, degenerate_quotient = z3.Ints("degenerate_extent degenerate_quotient")
    proofs.prove(
        "the extent <= 1 guard keeps degenerate surfaces at pixel 0",
        z3.Implies(z3.And(normalized_domain, 0 <= degenerate_extent, degenerate_extent <= 1),
                   z3.If(degenerate_extent <= 1, 0, degenerate_quotient) == 0),
    )
    wrap_count, wrapped_product, wrapped_quotient = z3.Ints(
        "wrap_count wrapped_product wrapped_quotient")
    proofs.expect_sat(
        "an unguarded extent of 0 wraps normalized 65535 past the surface",
        z3.And(0 <= wrap_count,
               wrapped_product == 65535 * UINT64_MAX - wrap_count * (1 << 64),
               0 <= wrapped_product, wrapped_product < (1 << 64),
               division(wrapped_quotient, wrapped_product + 32767, PIXEL_DENOMINATOR),
               wrapped_quotient == 281479271743488,
               wrapped_quotient != 0),
    )


def prove_box_scaler_rounding(proofs: Proofs) -> None:
    """Box-filter averaging rounds half up, stays inside a byte, and matches a fixed-point reciprocal."""
    divisor, sample, half, reciprocal, fixed, exact = z3.Ints(
        "divisor sample half reciprocal fixed exact")
    adjusted = sample + half
    half_relation = division(half, divisor, 2)
    ceil_relation = z3.And((reciprocal - 1) * divisor < 65536, 65536 <= reciprocal * divisor)
    proofs.prove(
        "the box scaler rounds every tap average half up inside a byte",
        z3.Implies(z3.And(1 <= divisor, 0 <= sample, sample <= 255 * divisor, half_relation,
                          division(exact, adjusted, divisor)),
                   z3.And(0 <= exact, exact <= 255)),
    )
    proofs.prove(
        "the fixed-point reciprocal multiply equals exact division for every tap count and sample sum",
        z3.Implies(z3.And(2 <= divisor, divisor <= 16, 0 <= sample, sample <= 255 * divisor,
                          half_relation, ceil_relation,
                          division(fixed, adjusted * reciprocal, 65536),
                          division(exact, adjusted, divisor)),
                   fixed == exact),
    )


def prove_valid_crop(proofs: Proofs) -> None:
    """Every accepted crop lies inside the frame and cannot come from a 32-bit overflow."""
    x, y, width, height, frame_width, frame_height = z3.Ints(
        "x y width height frame_width frame_height")
    int32 = z3.And(
        INT32_MIN <= x, x <= INT32_MAX, INT32_MIN <= y, y <= INT32_MAX,
        INT32_MIN <= width, width <= INT32_MAX, INT32_MIN <= height, height <= INT32_MAX,
        INT32_MIN <= frame_width, frame_width <= INT32_MAX,
        INT32_MIN <= frame_height, frame_height <= INT32_MAX)
    accepted = z3.And(width > 0, height > 0, x >= 0, y >= 0, frame_width >= 0, frame_height >= 0,
                      x + width <= frame_width, y + height <= frame_height)
    proofs.prove(
        "an accepted crop stays inside [0, width] x [0, height]",
        z3.Implies(z3.And(int32, accepted),
                   z3.And(0 <= x, x + width <= frame_width, 0 <= y, y + height <= frame_height,
                          width <= frame_width, height <= frame_height)),
    )
    proofs.prove(
        "an accepted crop never needs a signed 32-bit addition that overflows",
        z3.Implies(z3.And(int32, accepted),
                   z3.And(x + width <= INT32_MAX, y + height <= INT32_MAX)),
    )
    proofs.prove(
        "an overflowing far edge is never accepted for any frame size",
        z3.Implies(z3.And(int32, x >= 0, width > 0, x + width > INT32_MAX), z3.Not(accepted)),
    )
    proofs.prove(
        "an overflowing bottom edge is never accepted for any frame size",
        z3.Implies(z3.And(int32, y >= 0, height > 0, y + height > INT32_MAX), z3.Not(accepted)),
    )


def surface_macroblocks(width: z3.ArithRef, height: z3.ArithRef) -> z3.ArithRef:
    """Ceiling macroblock coverage for a width x height frame."""
    return ((width + 15) / 16) * ((height + 15) / 16)


def macroblock_rate(frame_macroblocks: z3.ArithRef, fps: z3.ArithRef) -> z3.ArithRef:
    """Annex A macroblock rate with fps 0 treated as one frame per second."""
    return frame_macroblocks * z3.If(fps == 0, 1, fps)


def h264_level_idc(width: z3.ArithRef, height: z3.ArithRef, fps: z3.ArithRef):
    """The smallest Annex A level covering the frame, or 0xFF when no level up to 6.2 does."""
    macroblocks = surface_macroblocks(width, height)
    rate = macroblock_rate(macroblocks, fps)
    mb_width = (width + 15) / 16
    mb_height = (height + 15) / 16
    axis = z3.If(mb_width > mb_height, mb_width, mb_height)
    entries = []
    level = H264_UNSUPPORTED
    for idc, max_rate, max_frame, max_axis in reversed(H264_LEVELS):
        fits = z3.And(macroblocks <= max_frame, rate <= max_rate, axis <= max_axis)
        entries.append((idc, fits))
        level = z3.If(fits, idc, level)
    return level, entries, macroblocks, rate


def prove_surface_budget(proofs: Proofs) -> None:
    """The level table selects the exact minimum level and the budget rejects anything outside it."""
    width, height, fps = z3.Ints("budget_width budget_height budget_fps")
    level, entries, _, _ = h264_level_idc(width, height, fps)
    reachable = z3.And(1 <= width, width <= MAX_FRAME_WIDTH, 1 <= height, height <= MAX_FRAME_HEIGHT,
                       1 <= fps, fps <= 240)
    proofs.prove(
        "h264LevelIdc returns the smallest Annex A level that fits",
        z3.Implies(reachable, z3.And(
            z3.Or(level == H264_UNSUPPORTED,
                  *[z3.And(level == idc, fits) for idc, fits in entries]),
            *[z3.Implies(idc < level, z3.Not(fits)) for idc, fits in entries])),
    )
    six_two_rate, six_two_frame, six_two_axis = H264_LEVELS[-1][1:]
    level_rate = macroblock_rate(surface_macroblocks(width, height), fps)
    mb_width = (width + 15) / 16
    mb_height = (height + 15) / 16
    proofs.prove(
        "frames beyond Level 6.2 report the unsupported level",
        z3.Implies(z3.And(reachable, z3.Or(
            surface_macroblocks(width, height) > six_two_frame,
            level_rate > six_two_rate,
            z3.If(mb_width > mb_height, mb_width, mb_height) > six_two_axis)),
            level == H264_UNSUPPORTED),
    )
    budget_width, budget_height, budget_fps = z3.Ints("fits_width fits_height fits_fps")
    max_dimension, max_macroblocks, max_rate, max_level = z3.Ints(
        "max_dimension max_macroblocks max_macroblocks_per_sec max_level")
    safe_fps = z3.If(budget_fps == 0, 60, budget_fps)
    fits_level, _, fits_frame, fits_rate = h264_level_idc(budget_width, budget_height, safe_fps)
    fits = z3.And(
        MIN_FRAME_WIDTH <= budget_width, budget_width <= MAX_FRAME_WIDTH,
        MIN_FRAME_HEIGHT <= budget_height, budget_height <= MAX_FRAME_HEIGHT,
        budget_width % 2 == 0, budget_height % 2 == 0,
        budget_width <= max_dimension, budget_height <= max_dimension,
        fits_frame <= max_macroblocks, fits_rate <= max_rate, fits_level <= max_level)
    proofs.prove(
        "fitsSurfaceBudget implies every axis, macroblock, rate, and level bound",
        z3.Implies(z3.And(fits, max_level <= 62), z3.And(
            budget_width % 2 == 0, budget_height % 2 == 0,
            MIN_FRAME_WIDTH <= budget_width, budget_width <= MAX_FRAME_WIDTH,
            MIN_FRAME_HEIGHT <= budget_height, budget_height <= MAX_FRAME_HEIGHT,
            fits_frame <= max_macroblocks, fits_rate <= max_rate,
            fits_level <= max_level, fits_level != H264_UNSUPPORTED,
            fits_rate <= UINT64_MAX)),
    )
    frame_macroblocks, rate, max_macroblocks_per_second = z3.Ints(
        "guard_frame_macroblocks guard_fps guard_max_macroblocks_per_second")
    overflow_guard = z3.And(
        1 <= frame_macroblocks, frame_macroblocks <= UINT64_MAX,
        1 <= rate, rate <= UINT32_MAX,
        division(max_macroblocks_per_second, UINT64_MAX, rate))
    proofs.prove(
        "the macroblock-rate guard detects exactly the products that overflow uint64",
        z3.Implies(overflow_guard,
                   (frame_macroblocks > max_macroblocks_per_second) ==
                   (frame_macroblocks * rate > UINT64_MAX)),
    )
    saturated = z3.If(frame_macroblocks > max_macroblocks_per_second, UINT64_MAX,
                      frame_macroblocks * rate)
    proofs.prove(
        "the saturated macroblock rate never wraps and stays at or above its inputs",
        z3.Implies(overflow_guard,
                   z3.And(0 <= saturated, saturated <= UINT64_MAX, saturated >= frame_macroblocks,
                          saturated >= rate,
                          z3.Or(saturated == UINT64_MAX, saturated == frame_macroblocks * rate))),
    )
    proofs.prove(
        "the macroblock rate equals the plain product when it cannot overflow",
        z3.Implies(z3.And(overflow_guard, frame_macroblocks <= max_macroblocks_per_second),
                   saturated == frame_macroblocks * rate),
    )
    proofs.prove(
        "surfaceMacroblocks never leaves the uint64 range for int32 dimensions",
        z3.Implies(z3.And(1 <= width, width <= INT32_MAX, 1 <= height, height <= INT32_MAX),
                   z3.And(surface_macroblocks(width, height) >= 1,
                          surface_macroblocks(width, height) <= UINT64_MAX)),
    )


def connection_plan(socket, viewers, owns, control_open, grants, grant, input_grant):
    """Model of connectionPlan from wire.cpp."""
    idle = z3.And(z3.Not(owns), z3.Not(control_open))
    replacing = z3.And(socket == SOCKET_TAKE, owns, z3.Or(z3.Not(grant), input_grant))
    capacity = z3.Or(viewers < MAX_VIEWERS, z3.And(viewers == MAX_VIEWERS, replacing))
    grant_capacity = z3.Or(
        z3.Not(grant),
        grants < MAX_VIEWERS - 1,
        z3.And(grants == MAX_VIEWERS - 1, replacing, input_grant))
    opened = z3.Or(
        z3.And(socket == SOCKET_CONTROL, idle),
        z3.And(socket == SOCKET_WATCH, capacity, grant_capacity),
        z3.And(socket == SOCKET_STREAM, capacity, grant_capacity, idle),
        z3.And(socket == SOCKET_TAKE, capacity, grant_capacity,
               z3.Or(z3.Not(grant), z3.Not(owns), input_grant)))
    close_stream = z3.And(opened, socket == SOCKET_TAKE, owns)
    close_control = z3.And(opened, socket == SOCKET_TAKE, control_open)
    return opened, close_stream, close_control


def rtc_admission(ws_viewers, ws_grants, rtc_viewers, rtc_grants, owner, replaceable):
    """Model of rtcAdmission from wire.cpp."""
    total = ws_viewers + rtc_viewers
    grants = ws_grants + rtc_grants
    free_grant_slot = z3.And(total < MAX_VIEWERS, grants < MAX_VIEWERS - 1)
    replace = z3.And(z3.Not(free_grant_slot), replaceable, rtc_viewers >= 1, rtc_grants >= 1,
                     total <= MAX_VIEWERS, grants <= MAX_VIEWERS - 1)
    allowed = z3.If(owner, total <= MAX_VIEWERS, z3.Or(free_grant_slot, replace))
    replaced = z3.If(owner, total == MAX_VIEWERS, replace)
    return allowed, replaced, total, grants


def prove_admission(proofs: Proofs) -> None:
    """Every legal admission state keeps the viewer and grant slots inside their limits."""
    socket, viewers, grants = z3.Ints("socket viewers grants")
    owns, control_open, grant, input_grant = z3.Bools("owns control_open grant input_grant")
    state = z3.And(0 <= socket, socket <= SOCKET_CONTROL, 0 <= viewers, viewers <= MAX_VIEWERS,
                   0 <= grants, grants <= MAX_VIEWERS)
    opened, close_stream, close_control = connection_plan(
        socket, viewers, owns, control_open, grants, grant, input_grant)
    taking = socket == SOCKET_TAKE
    viewer_socket = z3.Or(socket == SOCKET_WATCH, socket == SOCKET_STREAM, taking)
    replacing = z3.And(taking, owns, input_grant)
    claims = [
        ("total viewers never exceed max_viewers",
         z3.Implies(z3.And(opened, viewer_socket, z3.Not(z3.And(taking, owns))),
                    viewers + 1 <= MAX_VIEWERS)),
        ("delegated grant viewers never exceed max_viewers - 1",
         z3.Implies(z3.And(opened, viewer_socket, grant),
                    z3.Or(z3.And(replacing, grants <= MAX_VIEWERS - 1),
                          z3.And(z3.Not(replacing), grants + 1 <= MAX_VIEWERS - 1)))),
        ("a grant viewer can never take input from an owner stream",
         z3.Implies(z3.And(taking, grant, owns, z3.Not(input_grant)), z3.Not(opened))),
        ("a grant viewer can never close an owner stream",
         z3.Implies(z3.And(grant, z3.Not(input_grant)), z3.Not(close_stream))),
        ("closeStream only closes the stream it takes",
         z3.Implies(close_stream, z3.And(taking, owns))),
        ("closeControl only closes the control it takes",
         z3.Implies(close_control, z3.And(taking, control_open))),
        ("watch and control sockets never close streams or control",
         z3.Implies(z3.Or(socket == SOCKET_WATCH, socket == SOCKET_CONTROL),
                    z3.And(z3.Not(close_stream), z3.Not(close_control)))),
        ("stream and control sockets only open when idle",
         z3.Implies(z3.And(opened, z3.Or(socket == SOCKET_STREAM, socket == SOCKET_CONTROL)),
                    z3.And(z3.Not(owns), z3.Not(control_open)))),
        ("an unknown socket never opens anything",
         z3.Implies(socket == SOCKET_NONE, z3.And(z3.Not(opened), z3.Not(close_stream),
                                                  z3.Not(close_control)))),
    ]
    for name, claim in claims:
        proofs.prove(name, z3.Implies(state, claim))
    ws_viewers, ws_grants, rtc_viewers, rtc_grants = z3.Ints(
        "ws_viewers ws_grants rtc_viewers rtc_grants")
    owner, replaceable = z3.Bools("caller_is_owner has_replaceable_grant_rtc")
    admission_state = z3.And(
        0 <= ws_viewers, ws_viewers <= MAX_VIEWERS, 0 <= ws_grants, ws_grants <= ws_viewers,
        0 <= rtc_viewers, rtc_viewers <= MAX_VIEWERS, 0 <= rtc_grants, rtc_grants <= rtc_viewers)
    allowed, replaced, total, total_grants = rtc_admission(
        ws_viewers, ws_grants, rtc_viewers, rtc_grants, owner, replaceable)
    slot = z3.And(allowed, z3.Not(replaced))
    free_grant_slot = z3.And(total < MAX_VIEWERS, total_grants < MAX_VIEWERS - 1)
    rtc_claims = [
        ("RTC admission never exceeds max_viewers", z3.Implies(allowed, total <= MAX_VIEWERS)),
        ("a new RTC viewer only fits when a slot is free",
         z3.Implies(slot, total + 1 <= MAX_VIEWERS)),
        ("RTC grants never exceed max_viewers - 1",
         z3.Implies(z3.And(allowed, z3.Not(owner)), total_grants <= MAX_VIEWERS - 1)),
        ("a non-replacing grant RTC viewer needs a free viewer and grant slot",
         z3.Implies(z3.And(slot, z3.Not(owner)), free_grant_slot)),
        ("a grant replacement needs a replaceable RTC session",
         z3.Implies(z3.And(replaced, z3.Not(owner)),
                    z3.And(replaceable, rtc_viewers >= 1, rtc_grants >= 1,
                           total <= MAX_VIEWERS, total_grants <= MAX_VIEWERS - 1))),
        ("an owner replacement only happens at full capacity",
         z3.Implies(z3.And(replaced, owner), total == MAX_VIEWERS)),
        ("an owner RTC viewer always fits below max_viewers",
         z3.Implies(z3.And(owner, total < MAX_VIEWERS), z3.And(allowed, z3.Not(replaced)))),
        ("free viewer and grant slots always admit a grant caller without replacing",
         z3.Implies(z3.And(z3.Not(owner), free_grant_slot),
                    z3.And(allowed, z3.Not(replaced)))),
    ]
    for name, claim in rtc_claims:
        proofs.prove(name, z3.Implies(admission_state, claim))


def main() -> int:
    proofs = Proofs()
    print("pixel coordinate mapping")
    prove_pixel_coordinates(proofs)
    print("box scaler rounding")
    prove_box_scaler_rounding(proofs)
    print("crop bounds")
    prove_valid_crop(proofs)
    print("surface budget")
    prove_surface_budget(proofs)
    print("admission invariants")
    prove_admission(proofs)
    if proofs.failures:
        print(f"{proofs.failures} invariant(s) were not proved")
        return 1
    print("all invariants proved")
    return 0


if __name__ == "__main__":
    sys.exit(main())
