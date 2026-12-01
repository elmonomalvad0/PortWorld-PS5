/*
 * The runtime's host-function tables (core/base/host.h: HOST_OVERRIDE, HOST_OBSERVER, HOST_FUNCTION) in the data
 * segment, after .data. cpu/hostfn.c walks them through __start_mkw_* / __stop_mkw_*, which the linker defines for
 * output sections with these names. Without this script lld left them as orphans next to the RELRO segment, in the
 * gap PS5_Vulkan's converter needs for the process parameters ("LLVM layout leaves no room for PS5 process
 * parameters"); and with --gc-sections they were dropped whole (nothing names them but __start_/__stop_), the tables
 * then empty with no error. KEEP holds them; ps5/toolchain/link_title.sh adds this script after PS5_Vulkan's.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
SECTIONS {
    mkw_ovr : { KEEP(*(mkw_ovr)) } : data
    mkw_obs : { KEEP(*(mkw_obs)) } : data
    mkw_fns : { KEEP(*(mkw_fns)) } : data
} INSERT AFTER .data;
