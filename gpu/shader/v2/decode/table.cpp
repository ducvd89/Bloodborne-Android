// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/table.h"

#include <array>
#include <span>

namespace GcnV2 {

namespace {

constexpr u32 Sop2Count = 45, SopkCount = 22, Sop1Count = 54, SopcCount = 17, SoppCount = 27;
constexpr u32 VopcCount = 248, Vop2Count = 60, Vop1Count = 86, Vop3Count = 1024;
constexpr u32 VintrpCount = 3, SmrdCount = 32, DsCount = 256, MubufCount = 114, MtbufCount = 8;
constexpr u32 MimgCount = 112, ExpCount = 1, Vop3pCount = 35;

struct Tables {
    std::array<InstFormat, Sop2Count> sop2{};
    std::array<InstFormat, SopkCount> sopk{};
    std::array<InstFormat, Sop1Count> sop1{};
    std::array<InstFormat, SopcCount> sopc{};
    std::array<InstFormat, SoppCount> sopp{};
    std::array<InstFormat, VopcCount> vopc{};
    std::array<InstFormat, Vop2Count> vop2{};
    std::array<InstFormat, Vop1Count> vop1{};
    std::array<InstFormat, Vop3Count> vop3{};
    std::array<InstFormat, VintrpCount> vintrp{};
    std::array<InstFormat, SmrdCount> smrd{};
    std::array<InstFormat, DsCount> ds{};
    std::array<InstFormat, MubufCount> mubuf{};
    std::array<InstFormat, MtbufCount> mtbuf{};
    std::array<InstFormat, MimgCount> mimg{};
    std::array<InstFormat, ExpCount> exp{};
    std::array<InstFormat, Vop3pCount> vop3p{};
    std::array<const char*, Sop2Count> sop2_names{};
    std::array<const char*, SopkCount> sopk_names{};
    std::array<const char*, Sop1Count> sop1_names{};
    std::array<const char*, SopcCount> sopc_names{};
    std::array<const char*, SoppCount> sopp_names{};
    std::array<const char*, VopcCount> vopc_names{};
    std::array<const char*, Vop2Count> vop2_names{};
    std::array<const char*, Vop1Count> vop1_names{};
    std::array<const char*, Vop3Count> vop3_names{};
    std::array<const char*, VintrpCount> vintrp_names{};
    std::array<const char*, SmrdCount> smrd_names{};
    std::array<const char*, DsCount> ds_names{};
    std::array<const char*, MubufCount> mubuf_names{};
    std::array<const char*, MtbufCount> mtbuf_names{};
    std::array<const char*, MimgCount> mimg_names{};
    std::array<const char*, ExpCount> exp_names{};
    std::array<const char*, Vop3pCount> vop3p_names{};

    constexpr std::span<InstFormat> Formats(Encoding encoding) noexcept {
        switch (encoding) {
        case Encoding::SOP2: return sop2;
        case Encoding::SOPK: return sopk;
        case Encoding::SOP1: return sop1;
        case Encoding::SOPC: return sopc;
        case Encoding::SOPP: return sopp;
        case Encoding::VOPC: return vopc;
        case Encoding::VOP2: return vop2;
        case Encoding::VOP1: return vop1;
        case Encoding::VOP3: return vop3;
        case Encoding::VINTRP: return vintrp;
        case Encoding::SMRD: return smrd;
        case Encoding::DS: return ds;
        case Encoding::MUBUF: return mubuf;
        case Encoding::MTBUF: return mtbuf;
        case Encoding::MIMG: return mimg;
        case Encoding::EXP: return exp;
        case Encoding::VOP3P: return vop3p;
        default: return {};
        }
    }

    constexpr std::span<const InstFormat> Formats(Encoding encoding) const noexcept {
        switch (encoding) {
        case Encoding::SOP2: return sop2;
        case Encoding::SOPK: return sopk;
        case Encoding::SOP1: return sop1;
        case Encoding::SOPC: return sopc;
        case Encoding::SOPP: return sopp;
        case Encoding::VOPC: return vopc;
        case Encoding::VOP2: return vop2;
        case Encoding::VOP1: return vop1;
        case Encoding::VOP3: return vop3;
        case Encoding::VINTRP: return vintrp;
        case Encoding::SMRD: return smrd;
        case Encoding::DS: return ds;
        case Encoding::MUBUF: return mubuf;
        case Encoding::MTBUF: return mtbuf;
        case Encoding::MIMG: return mimg;
        case Encoding::EXP: return exp;
        case Encoding::VOP3P: return vop3p;
        default: return {};
        }
    }

    constexpr std::span<const char*> Names(Encoding encoding) noexcept {
        switch (encoding) {
        case Encoding::SOP2: return sop2_names;
        case Encoding::SOPK: return sopk_names;
        case Encoding::SOP1: return sop1_names;
        case Encoding::SOPC: return sopc_names;
        case Encoding::SOPP: return sopp_names;
        case Encoding::VOPC: return vopc_names;
        case Encoding::VOP2: return vop2_names;
        case Encoding::VOP1: return vop1_names;
        case Encoding::VOP3: return vop3_names;
        case Encoding::VINTRP: return vintrp_names;
        case Encoding::SMRD: return smrd_names;
        case Encoding::DS: return ds_names;
        case Encoding::MUBUF: return mubuf_names;
        case Encoding::MTBUF: return mtbuf_names;
        case Encoding::MIMG: return mimg_names;
        case Encoding::EXP: return exp_names;
        case Encoding::VOP3P: return vop3p_names;
        default: return {};
        }
    }

    constexpr std::span<const char* const> Names(Encoding encoding) const noexcept {
        switch (encoding) {
        case Encoding::SOP2: return sop2_names;
        case Encoding::SOPK: return sopk_names;
        case Encoding::SOP1: return sop1_names;
        case Encoding::SOPC: return sopc_names;
        case Encoding::SOPP: return sopp_names;
        case Encoding::VOPC: return vopc_names;
        case Encoding::VOP2: return vop2_names;
        case Encoding::VOP1: return vop1_names;
        case Encoding::VOP3: return vop3_names;
        case Encoding::VINTRP: return vintrp_names;
        case Encoding::SMRD: return smrd_names;
        case Encoding::DS: return ds_names;
        case Encoding::MUBUF: return mubuf_names;
        case Encoding::MTBUF: return mtbuf_names;
        case Encoding::MIMG: return mimg_names;
        case Encoding::EXP: return exp_names;
        case Encoding::VOP3P: return vop3p_names;
        default: return {};
        }
    }

    constexpr Tables() {
#define FORMAT(cls, cat, srcs, dsts, src_type, dst_type)                                          \
    InstFormat {                                                                                  \
        InstClass::cls, InstCategory::cat, srcs, dsts, ScalarType::src_type, ScalarType::dst_type \
    }
#define GCN_OP(enc, number, name, ...)                                                            \
    Formats(Encoding::enc)[number] = FORMAT(__VA_ARGS__);                                         \
    Names(Encoding::enc)[number] = #name;
#define GCN_FORM(enc, number, ...) Formats(Encoding::enc)[number] = FORMAT(__VA_ARGS__);
#include "gcn/isa_table.inc"
#undef GCN_OP
#undef GCN_FORM
#undef FORMAT
    }
};

constinit const Tables tables{};
constexpr InstFormat UndefinedFormat{};

} // namespace

const InstFormat& FormatOf(Encoding encoding, u32 number) noexcept {
    const auto formats = tables.Formats(encoding);
    return number < formats.size() ? formats[number] : UndefinedFormat;
}

std::string_view NameOf(Encoding encoding, u32 number) noexcept {
    // A VOP3 form of VOPC/VOP2/VOP1 has its native encoding's name.
    if (encoding == Encoding::VOP3) {
        if (number >= Vop3Form::VopcFirst && number <= Vop3Form::VopcLast) {
            return NameOf(Encoding::VOPC, number);
        }
        if (number >= Vop3Form::Vop2First && number <= Vop3Form::Vop2Last) {
            return NameOf(Encoding::VOP2, number - Vop3Form::Vop2First);
        }
        if (number >= Vop3Form::Vop1First && number <= Vop3Form::Vop1Last) {
            return NameOf(Encoding::VOP1, number - Vop3Form::Vop1First);
        }
    }
    const auto names = tables.Names(encoding);
    if (number >= names.size() || names[number] == nullptr) {
        return "?";
    }
    return names[number];
}

} // namespace GcnV2
