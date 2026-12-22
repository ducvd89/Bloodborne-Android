// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/plan/plan.h"

#include <cstdio>

namespace GcnV2::Plan {

const char* ResourceKindName(ResourceKind kind) noexcept {
    switch (kind) {
    case ResourceKind::Buffer:
        return "buffer";
    case ResourceKind::Image:
        return "image";
    case ResourceKind::Sampler:
        return "sampler";
    case ResourceKind::Constant:
        return "constant";
    case ResourceKind::Shared:
        return "shared";
    case ResourceKind::Gds:
        return "gds";
    }
    return "?";
}

void Add(Stats& stats, const Plan& plan) {
    ++stats.programs;
    stats.memory_instructions += plan.memory_instructions;
    stats.resource_uses += plan.resource_uses;
    stats.traced += plan.traced;
    stats.immediate += plan.immediate;
    stats.dynamic_uses += plan.dynamic_uses;
    stats.constant_uses += plan.constant_uses;
    stats.shared_uses += plan.shared_uses;
    stats.gds_uses += plan.gds_uses;
    stats.export_nodes += plan.export_nodes;
    stats.interp_nodes += plan.interp_nodes;
    stats.clock_nodes += plan.clock_nodes;
    stats.swizzle_nodes += plan.swizzle_nodes;
    stats.resources += plan.resources.size();
    for (const Resource& resource : plan.resources) {
        ++stats.resources_by_kind[resource.kind];
    }
    for (const DynamicUse& use : plan.dynamic) {
        stats.dynamic_by_kind[use.kind] += use.uses;
        stats.dynamic_by_reason[use.reason] += use.uses;
    }
}

void Merge(Stats& stats, const Stats& other) {
    stats.programs += other.programs;
    stats.memory_instructions += other.memory_instructions;
    stats.resource_uses += other.resource_uses;
    stats.traced += other.traced;
    stats.immediate += other.immediate;
    stats.dynamic_uses += other.dynamic_uses;
    stats.constant_uses += other.constant_uses;
    stats.shared_uses += other.shared_uses;
    stats.gds_uses += other.gds_uses;
    stats.export_nodes += other.export_nodes;
    stats.interp_nodes += other.interp_nodes;
    stats.clock_nodes += other.clock_nodes;
    stats.swizzle_nodes += other.swizzle_nodes;
    stats.resources += other.resources;
    for (const auto& [kind, count] : other.resources_by_kind) {
        stats.resources_by_kind[kind] += count;
    }
    for (const auto& [kind, count] : other.dynamic_by_kind) {
        stats.dynamic_by_kind[kind] += count;
    }
    for (const auto& [reason, count] : other.dynamic_by_reason) {
        stats.dynamic_by_reason[reason] += count;
    }
}

namespace {

constexpr ResourceKind Kinds[] = {
    ResourceKind::Buffer,   ResourceKind::Image,  ResourceKind::Sampler,
    ResourceKind::Constant, ResourceKind::Shared, ResourceKind::Gds,
};

constexpr DynamicReason Reasons[] = {
    DynamicReason::Vgpr,      DynamicReason::Offset, DynamicReason::Phi,
    DynamicReason::Partial,   DynamicReason::Missing, DynamicReason::NonLinear,
    DynamicReason::Chain,
};

double Percent(u64 part, u64 total) {
    return total == 0 ? 100.0 : 100.0 * double(part) / double(total);
}

} // namespace

void Print(const char* label, const Stats& stats) {
    std::printf(
        "plan %s: programs %llu, memory instructions %llu, descriptor uses %llu: traced %llu "
        "(%.2f%%), immediate %llu (%.2f%%), dynamic %llu (%.2f%%); exports %llu, "
        "interpolation %llu, clocks %llu, swizzles %llu\n",
        label, (unsigned long long)stats.programs,
        (unsigned long long)stats.memory_instructions,
        (unsigned long long)stats.resource_uses, (unsigned long long)stats.traced,
        Percent(stats.traced, stats.resource_uses), (unsigned long long)stats.immediate,
        Percent(stats.immediate, stats.resource_uses), (unsigned long long)stats.dynamic_uses,
        Percent(stats.dynamic_uses, stats.resource_uses), (unsigned long long)stats.export_nodes,
        (unsigned long long)stats.interp_nodes, (unsigned long long)stats.clock_nodes,
        (unsigned long long)stats.swizzle_nodes);
    std::printf("  distinct resources (summed over programs): %llu:",
                (unsigned long long)stats.resources);
    for (const ResourceKind kind : Kinds) {
        const auto it = stats.resources_by_kind.find(kind);
        std::printf(" %s %llu,", ResourceKindName(kind),
                    (unsigned long long)(it == stats.resources_by_kind.end() ? 0 : it->second));
    }
    std::printf("\n  dynamic by kind:");
    for (const ResourceKind kind : Kinds) {
        const auto it = stats.dynamic_by_kind.find(kind);
        if (it != stats.dynamic_by_kind.end()) {
            std::printf(" %s %llu,", ResourceKindName(kind), (unsigned long long)it->second);
        }
    }
    std::printf("\n  dynamic by reason:");
    for (const DynamicReason reason : Reasons) {
        const auto it = stats.dynamic_by_reason.find(reason);
        if (it != stats.dynamic_by_reason.end()) {
            std::printf(" %s %llu,", DynamicReasonName(reason), (unsigned long long)it->second);
        }
    }
    std::printf("\n");
}

} // namespace GcnV2::Plan
