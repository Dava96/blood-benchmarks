#!/usr/bin/env python3
"""Generate WebAssembly validation corpus and synthetic benchmark artifacts (stdlib-only, deterministic)."""
import os
import random
import struct
import sys

MAGIC = b"\x00asm\x01\x00\x00\x00"


def uleb(v: int) -> bytes:
    assert v >= 0
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def sleb(v: int) -> bytes:
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if (v == 0 and (b & 0x40) == 0) or (v == -1 and (b & 0x40) != 0):
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def name(s: str) -> bytes:
    b = s.encode("utf-8")
    return uleb(len(b)) + b


def vec(items) -> bytes:
    return uleb(len(items)) + b"".join(items)


def section(sec_id: int, payload: bytes) -> bytes:
    return bytes([sec_id]) + uleb(len(payload)) + payload


def custom(cname: str, data: bytes) -> bytes:
    return section(0, name(cname) + data)


def functype(params: bytes, results: bytes) -> bytes:
    return b"\x60" + uleb(len(params)) + params + uleb(len(results)) + results


def funcbody(locals_runs, code: bytes) -> bytes:
    loc = uleb(len(locals_runs)) + b"".join(uleb(c) + bytes([t]) for c, t in locals_runs)
    b = loc + code
    return uleb(len(b)) + b


I32, I64, F32, F64, FUNCREF, EXTERNREF, VOID = 0x7F, 0x7E, 0x7D, 0x7C, 0x70, 0x6F, 0x40


def build_validation_corpus(out_dir: str):
    """Create ~55 valid and deliberately malformed .wasm modules."""
    os.makedirs(out_dir, exist_ok=True)
    cases = {}

    # --- VALID ---
    cases["v_empty"] = MAGIC
    cases["v_custom_only"] = MAGIC + custom("hello", b"\x01\x02\x03")
    cases["v_custom_empty_name"] = MAGIC + custom("", b"")
    cases["v_custom_between"] = (
        MAGIC
        + custom("a", b"1")
        + section(1, vec([functype(b"", b"")]))
        + custom("b", b"2")
        + section(3, vec([uleb(0)]))
        + custom("c", b"3")
        + section(10, vec([funcbody([], b"\x0b")]))
        + custom("d", b"4")
    )
    cases["v_add_i32"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32, I32]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(7, vec([name("add") + b"\x00" + uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x20\x01\x6a\x0b")]))
    )
    cases["v_all_types_ops"] = (
        MAGIC
        + section(1, vec([functype(b"", b""), functype(bytes([I32]), bytes([I32]))]))
        + section(2, vec([name("env") + name("imp") + b"\x00" + uleb(1)]))
        + section(3, vec([uleb(0), uleb(1)]))
        + section(4, vec([bytes([FUNCREF, 0x01]) + uleb(2) + uleb(4)]))
        + section(5, vec([bytes([0x01]) + uleb(1) + uleb(16)]))
        + section(6, vec([bytes([I32, 0x00, 0x41]) + sleb(42) + b"\x0b", bytes([I64, 0x01, 0x42]) + sleb(-7) + b"\x0b"]))
        + section(7, vec([name("run") + b"\x00" + uleb(2), name("mem") + b"\x02" + uleb(0)]))
        + section(8, uleb(1))
        + section(9, vec([uleb(0) + b"\x41\x00\x0b" + vec([uleb(1), uleb(2)])]))
        + section(12, uleb(2))
        + section(10, vec([
            funcbody([], b"\x0b"),
            funcbody([(2, I32), (1, I64), (1, F32), (1, F64)],
                     b"\x20\x00\x41\x00\x28\x02\x00\x6a"
                     b"\x20\x00\x41\x01\x6a\x36\x02\x04"
                     b"\x23\x01\x42\x05\x7c\x24\x01"
                     b"\x20\x03\x43" + struct.pack("<f", 1.5) + b"\x92\x1a"
                     b"\x20\x04\x44" + struct.pack("<d", -2.25) + b"\xa0\x1a"
                     b"\xc0\xc1"  # sign-ext
                     b"\x43\x00\x00\x00\x00\xfc\x00\x6a"  # trunc_sat
                     b"\x41\x00\x41\x00\x41\x01\xfc\x08\x01\x00"  # memory.init passive 1
                     b"\xfc\x09\x01"  # data.drop 1
                     b"\x10\x00\x0b"),
        ]))
        + section(11, vec([uleb(0) + b"\x41\x00\x0b" + name("hi"), uleb(1) + name("pass")]))
    )
    cases["v_polymorphic_unreachable"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x00\x1a\x1b\x6a\x7c\x00\x0b")]))
    )
    cases["v_br_and_br_if_loop"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([],
            b"\x02\x7f"        # block (result i32)
            b"\x03\x40"        # loop
            b"\x20\x00\x41\x01\x6b\x22\x00\x0d\x00"  # br_if 0 (loop)
            b"\x41\x2a\x0c\x01"  # i32.const 42; br 1 (block)
            b"\x0b"            # end loop
            b"\x41\x00"        # i32.const 0
            b"\x0b\x0b"        # end block, end fn
        )]))
    )
    cases["v_br_table_multi"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([],
            b"\x02\x7f\x02\x7f"
            b"\x41\x07\x20\x00\x0e\x02\x00\x01\x00"
            b"\x0b\x41\x01\x6a\x0b\x0b"
        )]))
    )
    cases["v_multivalue_block_if"] = (
        MAGIC
        + section(1, vec([
            functype(bytes([I32, I32]), bytes([I32, I32])),
            functype(b"", bytes([I32])),
        ]))
        + section(3, vec([uleb(1)]))
        + section(10, vec([funcbody([],
            b"\x41\x01\x41\x02\x41\x01\x04\x00\x0b"  # if without else, param==result==[i32,i32]
            b"\x6a\x0b"
        )]))
    )
    cases["v_if_else_void"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32]), b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x04\x40\x01\x05\x01\x0b\x0b")]))
    )
    cases["v_ref_func_declared_elem"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(9, vec([uleb(3) + b"\x00" + vec([uleb(0)])]))  # declarative elem
        + section(10, vec([funcbody([], b"\xd2\x00\xd1\x0b")]))
    )
    cases["v_ref_func_declared_export"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(7, vec([name("f") + b"\x00" + uleb(0)]))
        + section(10, vec([funcbody([], b"\xd2\x00\xd1\x0b")]))
    )
    cases["v_select_typed"] = (
        MAGIC
        + section(1, vec([functype(bytes([EXTERNREF]), bytes([EXTERNREF]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\xd0\x6f\x41\x01\x1c\x01\x6f\x0b")]))
    )
    cases["v_elem_expr_flags"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(4, vec([bytes([FUNCREF, 0x00]) + uleb(2)]))
        + section(9, vec([
            uleb(4) + b"\x41\x00\x0b" + vec([b"\xd2\x00\x0b", b"\xd0\x70\x0b"]),
            uleb(5) + bytes([EXTERNREF]) + vec([b"\xd0\x6f\x0b"]),
        ]))
        + section(10, vec([funcbody([], b"\x0b")]))
    )
    cases["v_padded_leb"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([b"\x80\x80\x00"]))  # padded 0 (3 bytes <= 5)
        + section(10, vec([funcbody([], b"\x41\x81\x80\x00\x0b")]))  # padded i32.const 1
    )
    cases["v_i32_min_max"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x41" + sleb(2147483647) + b"\x41" + sleb(-2147483648) + b"\x6a\x0b")]))
    )
    cases["v_i64_min_max"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I64]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x42" + sleb((1 << 63) - 1) + b"\x42" + sleb(-(1 << 63)) + b"\x7c\x0b")]))
    )
    cases["v_mem_max_65536"] = MAGIC + section(5, vec([bytes([0x01]) + uleb(0) + uleb(65536)]))
    cases["v_global_imp_init"] = (
        MAGIC
        + section(2, vec([name("e") + name("g") + b"\x03" + bytes([I32, 0x00])]))
        + section(6, vec([bytes([I32, 0x00, 0x23, 0x00, 0x0b])]))
    )
    cases["v_bulk_table_mem"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(4, vec([bytes([FUNCREF, 0x00]) + uleb(4), bytes([FUNCREF, 0x00]) + uleb(4)]))
        + section(5, vec([bytes([0x00]) + uleb(1)]))
        + section(9, vec([uleb(1) + b"\x00" + vec([uleb(0)])]))
        + section(10, vec([funcbody([],
            b"\x41\x00\x41\x00\x41\x01\xfc\x0a\x00\x00"  # memory.copy
            b"\x41\x00\x41\x2a\x41\x04\xfc\x0b\x00"      # memory.fill
            b"\x41\x00\x41\x00\x41\x01\xfc\x0c\x00\x00"  # table.init
            b"\xfc\x0d\x00"                                # elem.drop
            b"\x41\x00\x41\x00\x41\x01\xfc\x0e\x01\x00"  # table.copy
            b"\xd0\x70\x41\x01\xfc\x0f\x00\x1a"          # table.grow; drop
            b"\xfc\x10\x00\x1a"                            # table.size; drop
            b"\x41\x00\xd0\x70\x41\x01\xfc\x11\x00"      # table.fill
            b"\x0b"
        )]))
    )

    # --- INVALID (negative controls) ---
    cases["i_empty_file"] = b""
    cases["i_short_header"] = b"\x00asm\x01"
    cases["i_bad_magic"] = b"\x00bsm\x01\x00\x00\x00"
    cases["i_bad_version"] = b"\x00asm\x02\x00\x00\x00"
    cases["i_unknown_section"] = MAGIC + b"\x13\x00"
    cases["i_dup_section"] = MAGIC + section(1, vec([])) + section(1, vec([]))
    cases["i_order_section"] = MAGIC + section(5, vec([])) + section(1, vec([]))
    cases["i_datacount_after_code"] = (
        MAGIC + section(10, vec([])) + section(12, uleb(0))
    )
    cases["i_truncated_section"] = MAGIC + b"\x01\x10\x01\x60"
    cases["i_section_trailing_byte"] = MAGIC + section(1, vec([]) + b"\x00")
    cases["i_custom_bad_utf8"] = MAGIC + section(0, b"\x02\xff\xfe")
    cases["i_export_bad_utf8"] = (
        MAGIC + section(5, vec([b"\x00\x01"])) + section(7, uleb(1) + b"\x01\x80\x02\x00")
    )
    cases["i_dup_export"] = (
        MAGIC
        + section(5, vec([b"\x00\x01"]))
        + section(7, vec([name("m") + b"\x02\x00", name("m") + b"\x02\x00"]))
    )
    cases["i_bad_functype_form"] = MAGIC + section(1, vec([b"\x61\x00\x00"]))
    cases["i_bad_valtype"] = MAGIC + section(1, vec([functype(b"\x55", b"")]))
    cases["i_func_code_mismatch_1"] = (
        MAGIC + section(1, vec([functype(b"", b"")])) + section(3, vec([uleb(0)]))
    )
    cases["i_func_code_mismatch_2"] = (
        MAGIC + section(10, vec([funcbody([], b"\x0b")]))
    )
    cases["i_datacount_mismatch"] = MAGIC + section(12, uleb(1))
    cases["i_mem_too_large"] = MAGIC + section(5, vec([b"\x00" + uleb(65537)]))
    cases["i_mem_min_gt_max"] = MAGIC + section(5, vec([b"\x01" + uleb(4) + uleb(2)]))
    cases["i_mem_bad_flag"] = MAGIC + section(5, vec([b"\x09\x01"]))
    cases["i_start_bad_sig"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(8, uleb(0))
        + section(10, vec([funcbody([], b"\x41\x00\x0b")]))
    )
    cases["i_start_oob"] = MAGIC + section(8, uleb(0))
    cases["i_global_nonconst"] = MAGIC + section(6, vec([bytes([I32, 0x00, 0x01, 0x41, 0x00, 0x0b])]))
    cases["i_global_type_mismatch"] = MAGIC + section(6, vec([bytes([I64, 0x00, 0x41, 0x00, 0x0b])]))
    cases["i_global_mut_import_ref"] = (
        MAGIC
        + section(2, vec([name("e") + name("g") + b"\x03" + bytes([I32, 0x01])]))
        + section(6, vec([bytes([I32, 0x00, 0x23, 0x00, 0x0b])]))
    )
    cases["i_stack_underflow"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x6a\x0b")]))
    )
    cases["i_stack_leftover"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x41\x01\x41\x02\x0b")]))
    )
    cases["i_stack_type_mismatch"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x42\x01\x0b")]))
    )
    cases["i_missing_end_const_11"] = (
        # Last byte is 0x0B (immediate of i32.const 11), NOT an END opcode!
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x41\x0b")]))
    )
    cases["i_trailing_after_end"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x0b\x01")]))
    )
    cases["i_else_without_if"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x05\x0b")]))
    )
    cases["i_double_else"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32]), b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x04\x40\x05\x05\x0b\x0b")]))
    )
    cases["i_if_no_else_result"] = (
        MAGIC
        + section(1, vec([functype(bytes([I32]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x04\x7f\x41\x01\x0b\x0b")]))
    )
    cases["i_br_oob_label"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x0c\x01\x0b")]))
    )
    cases["i_br_table_mismatch"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([],
            b"\x02\x7e\x41\x00\x0e\x01\x00\x01\x0b\x1a\x41\x00\x0b"
        )]))
    )
    cases["i_local_oob"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x0b")]))
    )
    cases["i_global_set_immut"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(6, vec([bytes([I32, 0x00, 0x41, 0x00, 0x0b])]))
        + section(10, vec([funcbody([], b"\x41\x01\x24\x00\x0b")]))
    )
    cases["i_mem_load_no_mem"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x41\x00\x28\x02\x00\x0b")]))
    )
    cases["i_mem_bad_align"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(10, vec([funcbody([], b"\x41\x00\x28\x03\x00\x0b")]))  # i32.load align 8
    )
    cases["i_mem_size_nonzero_res"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(10, vec([funcbody([], b"\x3f\x01\x0b")]))
    )
    cases["i_leb_overlong_u32"] = (
        MAGIC + section(1, b"\x80\x80\x80\x80\x80\x00")
    )
    cases["i_leb_overflow_u32_5th"] = (
        MAGIC + section(1, b"\x80\x80\x80\x80\x10")
    )
    cases["i_leb_overflow_i32"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x41\x80\x80\x80\x80\x10\x0b")]))
    )
    cases["i_select_ref_untyped"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([FUNCREF]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\xd0\x70\xd0\x70\x41\x00\x1b\x0b")]))
    )
    cases["i_ref_func_undeclared"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([FUNCREF]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\xd2\x00\x0b")]))
    )
    cases["i_mem_init_no_datacount"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(10, vec([funcbody([], b"\x41\x00\x41\x00\x41\x00\xfc\x08\x00\x00\x0b")]))
        + section(11, vec([uleb(1) + name("a")]))
    )
    cases["i_too_many_locals"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([(0xFFFF_FFF0, I32)], b"\x0b")]))
    )
    cases["i_call_indirect_externref_table"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(4, vec([bytes([EXTERNREF, 0x00, 0x01])]))
        + section(10, vec([funcbody([], b"\x41\x00\x11\x00\x00\x0b")]))
    )
    cases["i_illegal_opcode"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x06\x0b")]))
    )
    V128 = 0x7B
    cases["v_simd_basic"] = (
        MAGIC
        + section(1, vec([functype(bytes([V128]), bytes([V128]))]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(6, vec([bytes([V128, 0x00, 0xfd, 0x0c]) + b"\x00" * 16 + b"\x0b"]))
        + section(10, vec([funcbody([],
            b"\x41\x00\xfd\x00\x04\x00"          # v128.load align=4
            b"\x20\x00\xfd\x0e"                   # i8x16.swizzle
            b"\xfd\x0c" + bytes(range(16))          # v128.const
            + b"\xfd\x0d" + bytes(range(16))        # i8x16.shuffle (lanes 0..15 < 32)
            + b"\x41\x2a\xfd\x17\x0f"            # i8x16.replace_lane 15
            + b"\x23\x00\xfd\x4d\xfd\x50"       # global.get 0; v128.not; v128.or
            + b"\x0b"
        )]))
    )
    cases["v_simd_load_store_lane"] = (
        MAGIC
        + section(1, vec([functype(bytes([V128]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(10, vec([funcbody([],
            b"\x41\x00\x20\x00\xfd\x54\x00\x00\x0f"  # v128.load8_lane a=0 l=15
            b"\xfd\x15\x0f\x1a"                            # i8x16.extract_lane_s 15; drop
            b"\x41\x00\x20\x00\xfd\x5b\x03\x00\x01"  # v128.store64_lane a=3 l=1
            b"\x20\x00\xfd\x53\x0b"                      # v128.any_true
        )]))
    )
    cases["i_simd_bad_align"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([V128]))]))
        + section(3, vec([uleb(0)]))
        + section(5, vec([b"\x00\x01"]))
        + section(10, vec([funcbody([], b"\x41\x00\xfd\x00\x05\x00\x0b")]))
    )
    cases["i_simd_shuffle_bad_lane"] = (
        MAGIC
        + section(1, vec([functype(bytes([V128, V128]), bytes([V128]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\x20\x01\xfd\x0d" + bytes([32] + [0]*15) + b"\x0b")]))
    )
    cases["i_simd_extract_bad_lane"] = (
        MAGIC
        + section(1, vec([functype(bytes([V128]), bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x20\x00\xfd\x1b\x04\x0b")]))  # i32x4.extract_lane 4
    )
    cases["i_simd_illegal_op"] = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\xfd\x9a\x01\x0b")]))  # 0xFD 154
    )
    cases["i_polymorphic_bad_type"] = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(10, vec([funcbody([], b"\x00\x42\x01\x6a\x0b")]))  # unreachable; i64.const 1; i32.add
    )

    for k, data in sorted(cases.items()):
        with open(os.path.join(out_dir, f"{k}.wasm"), "wb") as f:
            f.write(data)
    return len(cases)


def build_opt_unit_cases(out_dir: str):
    """Focused optimization unit tests with DCE, ref.func remapping, nop stripping, const folding."""
    os.makedirs(out_dir, exist_ok=True)
    # 1. Dead functions interleaved with live functions + import + start + elem + export + global ref.func
    types = [
        functype(b"", b""),                         # 0: () -> ()
        functype(bytes([I32]), bytes([I32])),       # 1: (i32) -> i32
    ]
    # func 0: import (i32)->i32
    # func 1: dead ()->()
    # func 2: live helper (i32)->i32 (called by 4)
    # func 3: dead (i32)->i32 (calls 1 and 5)
    # func 4: exported entry (i32)->i32 (calls 2 and 0, has nops + const fold)
    # func 5: dead ()->()
    # func 6: live start ()->() (calls 7)
    # func 7: live via start ()->()
    # func 8: live via elem (i32)->i32
    # func 9: live via global ref.func ()->()
    # func 10: live via ref.func in func 4 ()->() (declared in declarative elem)
    func_types = [0, 1, 1, 1, 0, 0, 0, 1, 0, 0]
    bodies = [
        funcbody([], b"\x0b"),                                                       # 1 dead
        funcbody([], b"\x20\x00\x01\x41\x0a\x41\x14\x6a\x6a\x0b"),                   # 2: x + (10+20)
        funcbody([], b"\x10\x01\x10\x05\x20\x00\x0b"),                               # 3 dead
        funcbody([],
            b"\x01\x41" + sleb(2147483647) + b"\x01\x41\x01\x6a"                     # INT32_MAX + 1 -> INT32_MIN
            b"\x41\x06\x41\x07\x6c\x6b"                                              # - (6*7)
            b"\x41\x63\x1a"                                                          # const 99; drop
            b"\x20\x00\x10\x02\x6a\x10\x00"                                          # + call 2, call 0
            b"\xd2\x0a\xd1\x6a\x0b"                                                  # + ref.is_null(ref.func 10)
        ),                                                                           # 4 live
        funcbody([], b"\x0b"),                                                       # 5 dead
        funcbody([], b"\x10\x07\x0b"),                                               # 6 start
        funcbody([], b"\x0b"),                                                       # 7 live
        funcbody([], b"\x20\x00\x41\x02\x6c\x0b"),                                   # 8 elem
        funcbody([], b"\x0b"),                                                       # 9 global ref
        funcbody([], b"\x0b"),                                                       # 10 ref.func
    ]
    mod = (
        MAGIC
        + custom("name", b"\x01\x02fake-names")
        + section(1, vec(types))
        + section(2, vec([name("env") + name("ext") + b"\x00" + uleb(1)]))
        + section(3, vec([uleb(t) for t in func_types]))
        + section(4, vec([bytes([FUNCREF, 0x00, 0x02])]))
        + section(6, vec([bytes([FUNCREF, 0x00, 0xd2]) + uleb(9) + b"\x0b"]))
        + section(7, vec([name("entry") + b"\x00" + uleb(4)]))
        + section(8, uleb(6))
        + section(9, vec([
            uleb(0) + b"\x41\x00\x0b" + vec([uleb(8)]),
            uleb(3) + b"\x00" + vec([uleb(10)]),
        ]))
        + section(10, vec(bodies))
        + custom("producers", b"dead-producer-metadata" * 10)
    )
    with open(os.path.join(out_dir, "opt_dce_fold.wasm"), "wb") as f:
        f.write(mod)

    # 2. Pure constant folding & wrapping check
    fold_mod = (
        MAGIC
        + section(1, vec([functype(b"", bytes([I32]))]))
        + section(3, vec([uleb(0)]))
        + section(7, vec([name("f") + b"\x00" + uleb(0)]))
        + section(10, vec([funcbody([],
            b"\x01"
            b"\x41" + sleb(2147483647)
            + b"\x01"
            + b"\x41" + sleb(1)
            + b"\x6a"  # wraps to -2147483648
            + b"\x41\x05\x41\x03\x6c"  # 15
            + b"\x6a"  # -2147483633
            + b"\x41\x07\x1a"  # drop
            + b"\x0b"
        )]))
    )
    with open(os.path.join(out_dir, "opt_fold_wrap.wasm"), "wb") as f:
        f.write(fold_mod)

    # 3. All defined functions dead -> Function & Code sections omitted
    all_dead = (
        MAGIC
        + section(1, vec([functype(b"", b"")]))
        + section(3, vec([uleb(0), uleb(0)]))
        + section(10, vec([funcbody([], b"\x0b"), funcbody([], b"\x0b")]))
        + custom("debug", b"x" * 100)
    )
    with open(os.path.join(out_dir, "opt_all_dead.wasm"), "wb") as f:
        f.write(all_dead)


def build_bench_module(path: str, n_live: int, n_dead: int, custom_kb: int, seed: int):
    """Build a synthetic Wasm 2.0 microbenchmark module seeded with dead functions (1/3 in
    bench_{medium,large,xl}), nops, foldable i32.const chains, mixed control flow,
    memory/global ops, call_indirect, and padded custom sections."""
    rng = random.Random(seed)
    n_total = n_live + n_dead
    # Interleave live and dead deterministically so DCE has to compact & remap everywhere.
    order = list(range(n_total))
    rng.shuffle(order)
    live_ids = sorted(order[:n_live])
    dead_ids = sorted(order[n_live:])
    # Map func index offset by 1 for import 0.
    imp_cnt = 1

    types = [
        functype(bytes([I32, I32]), bytes([I32])),       # 0
        functype(bytes([I32, I64]), bytes([I64])),       # 1
        functype(bytes([F64, F64]), bytes([F64])),       # 2
        functype(b"", b""),                              # 3
    ]

    # Assign each defined func a type (0..2; index 0..n_total-1 -> wasm func idx 1..n_total).
    # Keep first live func as type 3 (start).
    def_types = [rng.randint(0, 2) for _ in range(n_total)]
    start_def = live_ids[0]
    def_types[start_def] = 3

    live_by_type = {0: [], 1: [], 2: []}
    for d in live_ids:
        t = def_types[d]
        if t in live_by_type:
            live_by_type[t].append(imp_cnt + d)

    def make_body(di: int, is_live: bool) -> bytes:
        t = def_types[di]
        code = bytearray()
        if t == 3:
            # Start function: call first few live type-0 functions and drop.
            for tgt in live_by_type[0][:8]:
                code += b"\x41" + sleb(3) + b"\x41" + sleb(5) + b"\x10" + uleb(tgt) + b"\x1a"
            code.append(0x0B)
            return funcbody([], bytes(code))

        if t == 0:
            # (i32, i32) -> i32, locals: 4 i32
            # Loop + if/else + br_table + loads/stores + calls + foldable consts + nops
            n_chunks = rng.randint(14, 28)
            code += b"\x20\x00\x21\x02"  # acc = p0
            code += b"\x20\x01\x41\x0f\x71\x21\x03"  # n = p1 & 15
            # Loop
            code += b"\x02\x40\x03\x40"
            code += b"\x20\x03\x45\x0d\x01"  # if n == 0 break block
            for _ in range(n_chunks):
                kind = rng.randint(0, 9)
                if kind <= 2:
                    # Arithmetic + local
                    op = rng.choice([0x6A, 0x6B, 0x6C, 0x71, 0x72, 0x73, 0x74, 0x76])
                    code += b"\x20\x02\x20\x03" + bytes([op]) + b"\x21\x02"
                elif kind == 3:
                    # Foldable const chain + nop
                    a = rng.randint(-10000, 10000)
                    b = rng.randint(-10000, 10000)
                    op = rng.choice([0x6A, 0x6B, 0x6C])
                    code += b"\x01\x41" + sleb(a) + b"\x01\x41" + sleb(b) + bytes([op])
                    code += b"\x20\x02\x6a\x21\x02"
                elif kind == 4:
                    # Memory load/store (masked within 1 page)
                    off = rng.choice([0, 4, 8, 16, 32])
                    code += b"\x20\x03\x41\x02\x74\x21\x04"  # addr = n << 2
                    code += b"\x20\x04\x28\x02" + uleb(off) + b"\x20\x02\x73\x21\x02"
                    code += b"\x20\x04\x20\x02\x36\x02" + uleb(off)
                elif kind == 5:
                    # if/else
                    code += b"\x20\x02\x41\x01\x71\x04\x7f"
                    code += b"\x20\x02\x41\x03\x6a"
                    code += b"\x05"
                    code += b"\x20\x02\x41\x05\x6b"
                    code += b"\x0b\x21\x02"
                elif kind == 6:
                    # Global read/write + select
                    code += b"\x20\x02\x23\x00\x20\x03\x41\x01\x71\x1b\x22\x02\x24\x00"
                elif kind == 7:
                    # br_table
                    code += b"\x02\x7f\x02\x7f\x02\x7f"
                    code += b"\x20\x02\x20\x03\x0e\x02\x00\x01\x02"
                    code += b"\x0b\x41\x01\x6a\x0b\x41\x02\x6b\x0b\x21\x02"
                elif kind == 8:
                    # Dead const + nop
                    code += b"\x01\x41" + sleb(rng.randint(0, 999)) + b"\x1a"
                else:
                    # Call another function (if live, stay strictly within live set!)
                    pool = live_by_type[0] if is_live else ([imp_cnt + x for x in dead_ids if def_types[x] == 0] or live_by_type[0])
                    if pool:
                        tgt = rng.choice(pool)
                        code += b"\x20\x02\x41\x00\x10" + uleb(tgt) + b"\x21\x02"
            code += b"\x20\x03\x41\x01\x6b\x21\x03\x0c\x00\x0b\x0b"
            # Also call_indirect once
            code += b"\x20\x02\x20\x01\x41\x00\x11" + uleb(0) + uleb(0) + b"\x20\x02\x6a\x0b"
            return funcbody([(4, I32)], bytes(code))

        if t == 1:
            # (i32, i64) -> i64
            n_chunks = rng.randint(20, 40)
            code += b"\x20\x01"
            for _ in range(n_chunks):
                op = rng.choice([0x7C, 0x7D, 0x7E, 0x83, 0x84, 0x85])
                k = rng.randint(-(1 << 40), (1 << 40))
                code += b"\x42" + sleb(k) + bytes([op])
                if rng.random() < 0.25:
                    code += b"\x20\x00\xac\x85"  # i64.extend_i32_s; xor
                if rng.random() < 0.2:
                    code.append(0x01)
            code.append(0x0B)
            return funcbody([], bytes(code))

        # t == 2: (f64, f64) -> f64
        n_chunks = rng.randint(14, 28)
        code += b"\x20\x00"
        for _ in range(n_chunks):
            op = rng.choice([0xA0, 0xA1, 0xA2])
            v = rng.uniform(-100.0, 100.0)
            code += b"\x44" + struct.pack("<d", v) + bytes([op])
            if rng.random() < 0.25:
                code += b"\x20\x01\xa0"
        code.append(0x0B)
        return funcbody([], bytes(code))

    # Build bodies for all defined functions; ensure every live func is exported or reachable!
    bodies = [make_body(i, False) for i in range(n_total)]
    live_set = set(live_ids)
    for i in live_ids:
        bodies[i] = make_body(i, True)

    # Export 10% of live funcs + all live_by_type roots so DCE actually retains ~n_live!
    # Also chain remaining live funcs from a dispatcher or export enough roots.
    exports = [name("memory") + b"\x02" + uleb(0)]
    for k, d in enumerate(live_ids[:max(1, n_live // 4)]):
        exports.append(name(f"fn_{k}") + b"\x00" + uleb(imp_cnt + d))

    # Table containing first 16 live type-0 functions
    tbl_funcs = live_by_type[0][:16]
    table_sec = section(4, vec([bytes([FUNCREF, 0x00]) + uleb(max(1, len(tbl_funcs)))]))
    elem_sec = section(9, vec([uleb(0) + b"\x41\x00\x0b" + vec([uleb(f) for f in tbl_funcs])]))

    # Name custom section + debug padding
    custom_bytes = custom("producers", b"\x01\x08language\x01\x04wasm\x032.0")
    if custom_kb > 0:
        pat = b"DWARF-SIM-PAYLOAD-"
        custom_bytes += custom(".debug_info", (pat * ((custom_kb * 1024) // len(pat) + 1))[:custom_kb * 1024])
    n_named = min(n_total, 2000)
    name_entries = b"".join(uleb(imp_cnt + i) + name(f"func_{i}") for i in range(n_named))
    name_sub = uleb(n_named) + name_entries
    custom_bytes += custom("name", b"\x01" + uleb(len(name_sub)) + name_sub)

    data_payload = bytes((i * 131 + 17) & 0xFF for i in range(4096))

    mod = (
        MAGIC
        + section(1, vec(types))
        + section(2, vec([name("env") + name("host_fn") + b"\x00" + uleb(0)]))
        + section(3, vec([uleb(t) for t in def_types]))
        + table_sec
        + section(5, vec([bytes([0x01]) + uleb(2) + uleb(64)]))
        + section(6, vec([bytes([I32, 0x01, 0x41]) + sleb(12345) + b"\x0b"]))
        + section(7, vec(exports))
        + section(8, uleb(imp_cnt + start_def))
        + elem_sec
        + section(10, vec(bodies))
        + section(11, vec([uleb(0) + b"\x41\x00\x0b" + uleb(len(data_payload)) + data_payload]))
        + custom_bytes
    )
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(mod)
    return len(mod)


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "generated")
    n_corpus = build_validation_corpus(os.path.join(root, "corpus"))
    build_opt_unit_cases(os.path.join(root, "opt_unit"))
    s_med = build_bench_module(os.path.join(root, "bench_medium.wasm"), n_live=800, n_dead=400, custom_kb=128, seed=1)
    s_big = build_bench_module(os.path.join(root, "bench_large.wasm"), n_live=3200, n_dead=1600, custom_kb=512, seed=2)
    s_xl = build_bench_module(os.path.join(root, "bench_xl.wasm"), n_live=6400, n_dead=3200, custom_kb=1024, seed=3)
    print(f"corpus={n_corpus} medium={s_med} large={s_big} xl={s_xl}")


if __name__ == "__main__":
    main()