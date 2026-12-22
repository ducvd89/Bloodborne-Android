// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: the buffer formats a formatted access needs. BUFFER_*_FORMAT_*
// takes its dfmt/nfmt from the V# the draw binds, so the format is a draw-time specialization;
// MTBUF carries it in the instruction. Both are normalized here the way the old frontend's
// AccessFormat does (remapped data format, number format, swizzle and conversion).
#include "shader/v2/plan/plan.h"

#include "gcn/formats.h"

namespace GcnV2::Plan {

namespace {

BufferFormat FormatOfParts(u32 dfmt, u32 nfmt, Gcn::CompMapping swizzle) {
    const auto raw_format = Gcn::DataFormat(dfmt);
    BufferFormat format;
    format.raw_dfmt = u16(dfmt);
    format.raw_nfmt = u16(nfmt);
    format.data_format = Gcn::RemapDataFormat(raw_format);
    format.num_format =
        Gcn::RemapNumberFormat(Gcn::NumberFormat(nfmt), format.data_format);
    format.swizzle = swizzle;
    format.num_conversion = Gcn::MapNumberConversion(Gcn::NumberFormat(nfmt), raw_format);
    // dfmt 0 is the null/zero format, not a missing one: the old frontend's AccessFormat gave
    // FormatInvalid for it and its lowering read zeros and dropped stores. Keeping it valid makes
    // the plan, the module key and the generator treat the draw's empty V# as defined state.
    format.valid = true;
    return format;
}

} // namespace

bool FormatSupported(const BufferFormat& format) noexcept {
    if (!format.valid || format.num_conversion == Gcn::NumberConversion::SrgbToNorm) {
        return false;
    }
    if (format.data_format == Gcn::DataFormat::FormatInvalid) {
        // The zero format: a typed read is zero and a typed write is dropped (the old frontend's
        // "Skipping lowering for null buffer sharp"). No memory is touched, so it is supported.
        return true;
    }
    switch (format.data_format) {
    case Gcn::DataFormat::Format8:
    case Gcn::DataFormat::Format8_8:
    case Gcn::DataFormat::Format8_8_8_8:
        return format.num_format == Gcn::NumberFormat::Unorm ||
               format.num_format == Gcn::NumberFormat::Snorm ||
               format.num_format == Gcn::NumberFormat::Uint ||
               format.num_format == Gcn::NumberFormat::Sint;
    case Gcn::DataFormat::Format16:
    case Gcn::DataFormat::Format16_16:
    case Gcn::DataFormat::Format16_16_16_16:
        return format.num_format == Gcn::NumberFormat::Unorm ||
               format.num_format == Gcn::NumberFormat::Snorm ||
               format.num_format == Gcn::NumberFormat::Uint ||
               format.num_format == Gcn::NumberFormat::Sint ||
               format.num_format == Gcn::NumberFormat::Float;
    case Gcn::DataFormat::Format10_11_11:
        return format.num_format == Gcn::NumberFormat::Float;
    case Gcn::DataFormat::Format2_10_10_10:
        return format.num_format == Gcn::NumberFormat::Unorm ||
               format.num_format == Gcn::NumberFormat::Snorm ||
               format.num_format == Gcn::NumberFormat::Uint ||
               format.num_format == Gcn::NumberFormat::Sint;
    case Gcn::DataFormat::Format32:
    case Gcn::DataFormat::Format32_32:
    case Gcn::DataFormat::Format32_32_32:
    case Gcn::DataFormat::Format32_32_32_32:
        return format.num_format == Gcn::NumberFormat::Uint ||
               format.num_format == Gcn::NumberFormat::Sint ||
               format.num_format == Gcn::NumberFormat::Float;
    default:
        return false;
    }
}

BufferFormat FormatOfSharp(const Gcn::Buffer& sharp) noexcept {
    // A sharp whose type bits are not a buffer is the old frontend's GetSharp() Null(): its
    // format is the zero format, not a translation refusal. Canonicalizing it here keeps the
    // compute FormatSalt (which goes through GetSharp) and the translator's raw dwords agree.
    if (!sharp.Valid()) {
        return FormatOfParts(0, 0, Gcn::CompMapping{});
    }
    // The bind-time dst_sel is part of the format: a V# with the channels swapped must not share
    // the module of an identity one. An empty record count is not "no V#": the format is known
    // and the draw simply reads no element (the old frontend keeps the format too).
    return FormatOfParts(sharp.data_format, sharp.num_format, sharp.DstSelect());
}

BufferFormat FormatOfInstruction(u16 dfmt, u16 nfmt) noexcept {
    if (dfmt == 0) {
        return {};
    }
    // A typed instruction has no V# swizzle; RemapSwizzle only undoes the 11_11_10 and
    // 10_10_10_2 component swap of the descriptor's raw encoding.
    return FormatOfParts(dfmt, nfmt, Gcn::RemapSwizzle(Gcn::DataFormat(dfmt),
                                                       Gcn::IdentityMapping));
}

bool ResolveBufferFormats(Plan& plan, const BufferFormatFetcher& fetch, std::string* error) {
    for (Resource& resource : plan.resources) {
        if (resource.kind != ResourceKind::Buffer ||
            (resource.usage & UsageFormatted) == 0) {
            continue;
        }
        Gcn::Buffer sharp;
        if (!fetch || !fetch(resource, sharp)) {
            if (error != nullptr) {
                *error = "resource " + std::to_string(resource.slot) +
                         " has no readable V#";
            }
            return false;
        }
        resource.format = FormatOfSharp(sharp);
        if (!FormatSupported(resource.format)) {
            if (error != nullptr) {
                *error = "resource " + std::to_string(resource.slot) + " dfmt=" +
                         std::to_string(resource.format.raw_dfmt) + " nfmt=" +
                         std::to_string(resource.format.raw_nfmt) + " is not lowered";
            }
            return false;
        }
    }
    return true;
}

} // namespace GcnV2::Plan
