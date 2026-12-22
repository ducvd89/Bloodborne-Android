// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Expansion helpers for the X-macro tables that declare the GCN enums and register fields.
// A table carries names, values or bit widths; the file that owns the declaration picks the
// expansion.
#pragma once

/// An enum entry without an explicit value.
#define BB_X_NAME(name) name,
/// An enum entry with a hardware/API value.
#define BB_X_VALUE(name, value) name = value,
/// A struct member with a default value.
#define BB_X_MEMBER(type, name, init) type name = init;
/// A plain member; an empty `init` leaves it without an initializer, as written.
#define BB_X_DECL(type, name, init) type name init;
/// A bitfield member (an empty name is unnamed padding).
#define BB_X_FIELD(type, name, bits) type name : bits;
/// A data member without an initializer.
#define BB_X_PLAIN(type, name) type name;
/// A union member.
#define BB_X_ALIAS(type, name) type name;
