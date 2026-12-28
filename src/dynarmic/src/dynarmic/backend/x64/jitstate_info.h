// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <cstddef>

namespace Dynarmic::Backend::X64 {

/// The return stack as arrays of location descriptors and code (A32; the A64 emitter has its own).
template<typename JitStateType>
concept HasRSBArrays = requires(JitStateType state) { state.rsb_location_descriptors; };

struct JitStateInfo {
    template<typename JitStateType>
    static consteval size_t RsbArray(bool code) {
        if constexpr (HasRSBArrays<JitStateType>) {
            return (code ? offsetof(JitStateType, rsb_codeptrs) : offsetof(JitStateType, rsb_location_descriptors)) - JitStateType::Bias;
        } else {
            return 0;
        }
    }

    template<typename JitStateType>
    JitStateInfo(const JitStateType&)
            : offsetof_guest_MXCSR(offsetof(JitStateType, guest_MXCSR) - JitStateType::Bias)
            , offsetof_asimd_MXCSR(offsetof(JitStateType, asimd_MXCSR) - JitStateType::Bias)
            , offsetof_rsb_ptr(offsetof(JitStateType, rsb_ptr) - JitStateType::Bias)
            , rsb_ptr_mask(JitStateType::RsbPtrMask())
            , offsetof_rsb_location_descriptors(RsbArray<JitStateType>(false))
            , offsetof_rsb_codeptrs(RsbArray<JitStateType>(true))
            , offsetof_cpsr_nzcv(offsetof(JitStateType, cpsr_nzcv) - JitStateType::Bias)
            , offsetof_fpsr_exc(offsetof(JitStateType, fpsr_exc) - JitStateType::Bias)
            , offsetof_fpsr_qc(offsetof(JitStateType, fpsr_qc) - JitStateType::Bias)
            , offsetof_halt_reason(offsetof(JitStateType, halt_reason) - JitStateType::Bias) {}

    const size_t offsetof_guest_MXCSR;
    const size_t offsetof_asimd_MXCSR;
    const size_t offsetof_rsb_ptr;
    const size_t rsb_ptr_mask;
    const size_t offsetof_rsb_location_descriptors;
    const size_t offsetof_rsb_codeptrs;
    const size_t offsetof_cpsr_nzcv;
    const size_t offsetof_fpsr_exc;
    const size_t offsetof_fpsr_qc;
    const size_t offsetof_halt_reason;
};

}  // namespace Dynarmic::Backend::X64
