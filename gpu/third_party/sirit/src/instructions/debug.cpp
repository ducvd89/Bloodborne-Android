/* This file is part of the sirit project.
 * Copyright (c) 2019 sirit
 * This software may be used and distributed according to the terms of the
 * 3-Clause BSD License
 */

#include "sirit/sirit.h"

#include "common_types.h"
#include "stream.h"

namespace Sirit {

Id Module::Name(Id target, std::string_view name) {
    debug_name->Reserve(3 + WordsInString(name));
    *debug_name << spv::Op::OpName << target << name << EndOp{};
    return target;
}

Id Module::MemberName(Id type, u32 member, std::string_view name) {
    debug_name->Reserve(4 + WordsInString(name));
    *debug_name << spv::Op::OpMemberName << type << member << name << EndOp{};
    return type;
}

Id Module::String(std::string_view string) {
    debug->Reserve(3 + WordsInString(string));
    return *debug << OpId{spv::Op::OpString} << string << EndOp{};
}

Id Module::Source(spv::SourceLanguage source_language, Literal language_version,
                  std::optional<Id> file, std::string_view source) {
    debug->Reserve(3 + (file.has_value() ? 1u : 0u) + WordsInString(source));
    *debug << spv::Op::OpSource << source_language << language_version << file;
    if (!source.empty()) {
        // An omitted source operand and an empty string are both legal, but the shorter form
        // leaves the debug section to the file name the caller actually wrote.
        *debug << source;
    }
    return *debug << EndOp{};
}

Id Module::OpLine(Id file, Literal line, Literal column) {
    debug->Reserve(4);
    return *debug << spv::Op::OpLine << file << line << column << EndOp{};
}

} // namespace Sirit
