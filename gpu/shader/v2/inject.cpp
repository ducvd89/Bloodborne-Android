// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/inject.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

#include "games/game_profile.h"
#include "shim/bb_env.h"

extern "C" {
#if defined(__GNUC__) && !defined(_WIN32)
__attribute__((weak)) int runtime_mods_count(void);
__attribute__((weak)) const char* runtime_mods_root(void);
__attribute__((weak)) int runtime_mods_enabled(int index);
__attribute__((weak)) int runtime_mods_usable(int index);
__attribute__((weak)) int runtime_mods_locked(int index);
__attribute__((weak)) const char* runtime_mods_folder(int index);
#else
int runtime_mods_count(void);
const char* runtime_mods_root(void);
int runtime_mods_enabled(int index);
int runtime_mods_usable(int index);
int runtime_mods_locked(int index);
const char* runtime_mods_folder(int index);
#endif
}

namespace GcnV2::Inject {
namespace {

constexpr u32 InjectAbiVersion = 1;
constexpr u64 FnvOffset = 1469598103934665603ull;
constexpr u64 FnvPrime = 1099511628211ull;
constexpr size_t MaxSourceBytes = 64 * 1024;
constexpr u32 MaxExpressionDepth = 64;
constexpr auto PollInterval = std::chrono::milliseconds(400);

u64 Fnv(u64 hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const u8*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= FnvPrime;
    }
    return hash;
}

u64 SourceHash(std::string_view source, const std::array<float, 16>& params) {
    u64 hash = Fnv(FnvOffset, source.data(), source.size());
    hash = Fnv(hash, params.data(), params.size() * sizeof(float));
    hash = Fnv(hash, &InjectAbiVersion, sizeof(InjectAbiVersion));
    return hash;
}

bool SkipSpace(std::string_view text, size_t& pos) {
    while (pos < text.size()) {
        if (std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
            continue;
        }
        if (text[pos] == '#' ||
            (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '/')) {
            while (pos < text.size() && text[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < text.size() && !(text[pos] == '*' && text[pos + 1] == '/')) {
                ++pos;
            }
            pos = pos + 1 < text.size() ? pos + 2 : text.size();
            continue;
        }
        break;
    }
    return pos < text.size();
}

struct Token {
    enum class Kind : u8 { End, Ident, Number, Symbol } kind = Kind::End;
    std::string text;
    float number = 0.0f;
    size_t at = 0;
};

void Lex(std::string_view text, std::vector<Token>& tokens, std::string& error) {
    size_t pos = 0;
    while (SkipSpace(text, pos)) {
        Token token;
        token.at = pos;
        const char c = text[pos];
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const size_t start = pos;
            while (pos < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[pos])) || text[pos] == '_')) {
                ++pos;
            }
            token.kind = Token::Kind::Ident;
            token.text = std::string{text.substr(start, pos - start)};
        } else if (std::isdigit(static_cast<unsigned char>(c)) ||
                   (c == '.' && pos + 1 < text.size() &&
                    std::isdigit(static_cast<unsigned char>(text[pos + 1])))) {
            // strtof needs a terminated buffer; the token may end before the view does.
            char number[64];
            const size_t span = std::min(text.size() - pos, sizeof(number) - 1);
            std::memcpy(number, text.data() + pos, span);
            number[span] = '\0';
            char* end = nullptr;
            token.number = std::strtof(number, &end);
            if (end == number) {
                error = "line " + std::to_string(1 + std::count(text.begin(), text.begin() + pos,
                                                                '\n')) +
                        ": bad number";
                return;
            }
            pos += size_t(end - number);
            token.kind = Token::Kind::Number;
            token.text = std::string{text.substr(token.at, pos - token.at)};
        } else {
            const std::string_view two = text.substr(pos, 2);
            if (two == "+=" || two == "-=" || two == "*=" || two == "/=") {
                token.text = std::string{two};
                pos += 2;
            } else if (std::string_view{"()[]{}.,;=+-*/"}.find(c) != std::string_view::npos) {
                token.text = std::string(1, c);
                ++pos;
            } else {
                error = "line " +
                        std::to_string(1 + std::count(text.begin(), text.begin() + pos, '\n')) +
                        ": unexpected character";
                return;
            }
            token.kind = Token::Kind::Symbol;
        }
        tokens.push_back(std::move(token));
    }
    tokens.push_back(Token{});
}

const char* TypeName(Type type) {
    switch (type) {
    case Type::Float:
        return "float";
    case Type::Vec2:
        return "vec2";
    case Type::Vec3:
        return "vec3";
    case Type::Vec4:
        return "vec4";
    }
    return "?";
}

bool TypeFromName(std::string_view name, Type& type) {
    if (name == "float") {
        type = Type::Float;
    } else if (name == "vec2") {
        type = Type::Vec2;
    } else if (name == "vec3") {
        type = Type::Vec3;
    } else if (name == "vec4") {
        type = Type::Vec4;
    } else {
        return false;
    }
    return true;
}

class Parser {
public:
    Parser(std::string_view text, std::array<float, 16> params, Program& program)
        : program_{program}, params_{params} {
        Lex(text, tokens_, error_);
        current_ = 0;
        program_.params = params_;
        program_.present = true;
        program_.valid = false;
    }

    bool Run() {
        if (!error_.empty()) {
            return false;
        }
        while (!AtEnd()) {
            if (!StatementRule()) {
                return false;
            }
        }
        if (locals_.empty() && program_.statements.empty()) {
            error_ = "empty injection";
            return false;
        }
        program_.valid = true;
        return true;
    }

    const std::string& Error() const {
        return error_;
    }

private:
    struct Local {
        Type type = Type::Float;
        u32 slot = 0;
    };

    struct DepthGuard {
        explicit DepthGuard(u32& depth) : depth_(depth) {
            ok_ = ++depth_ <= MaxExpressionDepth;
        }
        ~DepthGuard() {
            --depth_;
        }
        [[nodiscard]] bool ok() const {
            return ok_;
        }
        u32& depth_;
        bool ok_ = false;
    };

    const Token& Peek(size_t ahead = 0) const {
        const size_t index = std::min(current_ + ahead, tokens_.size() - 1);
        return tokens_[index];
    }

    const Token& Take() {
        return tokens_[current_ < tokens_.size() - 1 ? current_++ : current_];
    }

    bool AtEnd() const {
        return Peek().kind == Token::Kind::End;
    }

    bool Symbol(std::string_view text, size_t ahead = 0) const {
        return Peek(ahead).kind == Token::Kind::Symbol && Peek(ahead).text == text;
    }

    bool Expect(std::string_view text) {
        if (!Symbol(text)) {
            return Fail("expected '" + std::string(text) + "'");
        }
        Take();
        return true;
    }

    bool Fail(std::string message) {
        if (error_.empty()) {
            error_ = std::move(message);
        }
        return false;
    }

    bool StatementRule() {
        Type declared{};
        if (Peek().kind == Token::Kind::Ident && TypeFromName(Peek().text, declared) &&
            Peek(1).kind == Token::Kind::Ident) {
            Take();
            const std::string name = Take().text;
            if (locals_.contains(name)) {
                return Fail("local '" + name + "' already declared");
            }
            if (!Expect("=")) {
                return false;
            }
            Expr value;
            if (!Expression(value) || !Expect(";")) {
                return false;
            }
            if (value.type != declared) {
                return Fail("cannot initialise " + std::string(TypeName(declared)) + " from " +
                            TypeName(value.type));
            }
            Statement statement;
            statement.kind = Statement::Kind::Declare;
            statement.type = declared;
            statement.local = next_local_++;
            statement.value = std::move(value);
            locals_.emplace(name, Local{declared, statement.local});
            program_.statements.push_back(std::move(statement));
            return true;
        }

        Statement statement;
        statement.kind = Statement::Kind::Assign;
        Type target_type = Type::Float;
        if (Peek().kind != Token::Kind::Ident) {
            return Fail("expected a declaration or an assignment");
        }
        const std::string name = Peek().text;
        if (name == "clip") {
            statement.clip_target = true;
            target_type = Type::Vec4;
            Take();
        } else {
            const auto it = locals_.find(name);
            if (it == locals_.end()) {
                return Fail("unknown name '" + name + "'");
            }
            statement.local = it->second.slot;
            target_type = it->second.type;
            Take();
        }
        if (Symbol(".")) {
            Take();
            if (!Swizzle(statement.swizzle, statement.swizzle_size)) {
                return false;
            }
            // The assignment writes components of the target itself: unlike an expression's
            // swizzle, this one must stay inside the target's width (the emitter indexes the
            // target's component vector by these numbers).
            if (statement.swizzle_size > Components(target_type)) {
                return Fail("swizzle component out of range");
            }
            for (u8 i = 0; i < statement.swizzle_size; ++i) {
                if (statement.swizzle[i] >= Components(target_type)) {
                    return Fail("swizzle component out of range");
                }
            }
            statement.has_swizzle = true;
            target_type = TypeFromComponents(statement.swizzle_size);
        }
        std::string op;
        if (Symbol("=") || Symbol("+=") || Symbol("-=") || Symbol("*=") || Symbol("/=")) {
            op = Take().text;
        } else {
            return Fail("expected an assignment");
        }
        Expr value;
        if (!Expression(value) || !Expect(";")) {
            return false;
        }
        if (op == "=") {
            if (value.type != target_type) {
                return Fail("cannot assign " + std::string(TypeName(value.type)) + " to " +
                            TypeName(target_type));
            }
            statement.compound = false;
        } else {
            ExprOp binary = ExprOp::Add;
            if (op == "-=") {
                binary = ExprOp::Sub;
            } else if (op == "*=") {
                binary = ExprOp::Mul;
            } else if (op == "/=") {
                binary = ExprOp::Div;
            }
            Type combined{};
            if (!Combine(target_type, value.type, combined) || combined != target_type) {
                return Fail("compound assignment of " + std::string(TypeName(value.type)) +
                            " to " + TypeName(target_type));
            }
            statement.compound = true;
            statement.assign_op = binary;
        }
        statement.type = target_type;
        statement.value = std::move(value);
        program_.statements.push_back(std::move(statement));
        return true;
    }

    static Type TypeFromComponents(u32 count) {
        return count <= 1 ? Type::Float
               : count == 2 ? Type::Vec2
               : count == 3 ? Type::Vec3
                            : Type::Vec4;
    }

    bool Swizzle(std::array<u8, 4>& swizzle, u8& size) {
        if (Peek().kind != Token::Kind::Ident) {
            return Fail("expected a swizzle");
        }
        const std::string text = Take().text;
        if (text.empty() || text.size() > 4) {
            return Fail("a swizzle has 1 to 4 components");
        }
        for (size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            const char* xyzw = "xyzw";
            const char* rgba = "rgba";
            const char* found = std::strchr(xyzw, c);
            if (found == nullptr) {
                found = std::strchr(rgba, c);
            }
            if (found == nullptr) {
                return Fail("bad swizzle component");
            }
            swizzle[i] = c == 'x' || c == 'r' ? 0
                         : c == 'y' || c == 'g' ? 1
                         : c == 'z' || c == 'b' ? 2
                                                : 3;
        }
        size = u8(text.size());
        return true;
    }

    bool Combine(Type left, Type right, Type& result) {
        if (left == right) {
            result = left;
            return true;
        }
        if (left == Type::Float) {
            result = right;
            return true;
        }
        if (right == Type::Float) {
            result = left;
            return true;
        }
        return false;
    }

    bool Expression(Expr& out) {
        const DepthGuard depth{depth_};
        if (!depth.ok()) {
            return Fail("expression is nested too deeply");
        }
        if (!Term(out)) {
            return false;
        }
        while (Symbol("+") || Symbol("-")) {
            const ExprOp op = Take().text == "+" ? ExprOp::Add : ExprOp::Sub;
            Expr right;
            if (!Term(right)) {
                return false;
            }
            Type type{};
            if (!Combine(out.type, right.type, type)) {
                return Fail("vector sizes do not match in an arithmetic expression");
            }
            Expr combined;
            combined.op = op;
            combined.type = type;
            combined.args.push_back(std::move(out));
            combined.args.push_back(std::move(right));
            out = std::move(combined);
        }
        return true;
    }

    bool Term(Expr& out) {
        if (!Unary(out)) {
            return false;
        }
        while (Symbol("*") || Symbol("/")) {
            const ExprOp op = Take().text == "*" ? ExprOp::Mul : ExprOp::Div;
            Expr right;
            if (!Unary(right)) {
                return false;
            }
            Type type{};
            if (!Combine(out.type, right.type, type)) {
                return Fail("vector sizes do not match in an arithmetic expression");
            }
            Expr combined;
            combined.op = op;
            combined.type = type;
            combined.args.push_back(std::move(out));
            combined.args.push_back(std::move(right));
            out = std::move(combined);
        }
        return true;
    }

    bool Unary(Expr& out) {
        const DepthGuard depth{depth_};
        if (!depth.ok()) {
            return Fail("expression is nested too deeply");
        }
        if (Symbol("-")) {
            Take();
            Expr value;
            if (!Unary(value)) {
                return false;
            }
            Expr negated;
            negated.op = ExprOp::Neg;
            negated.type = value.type;
            negated.args.push_back(std::move(value));
            out = std::move(negated);
            return true;
        }
        return Primary(out);
    }

    bool Primary(Expr& out) {
        if (Peek().kind == Token::Kind::Number) {
            out.op = ExprOp::Constant;
            out.type = Type::Float;
            out.value = Take().number;
            return Postfix(out);
        }
        if (Symbol("(")) {
            Take();
            if (!Expression(out) || !Expect(")")) {
                return false;
            }
            return Postfix(out);
        }
        if (Peek().kind != Token::Kind::Ident) {
            return Fail("expected a value");
        }
        const std::string name = Take().text;
        if (name == "clip") {
            out.op = ExprOp::Clip;
            out.type = Type::Vec4;
        } else if (name == "vertex_pos") {
            out.op = ExprOp::VertexPos;
            out.type = Type::Vec3;
        } else if (name == "time") {
            out.op = ExprOp::Time;
            out.type = Type::Float;
        } else if (name == "params" || name == "mod_params") {
            if (!Expect("[") || Peek().kind != Token::Kind::Number) {
                return Fail("expected params[0..3]");
            }
            const float index = Take().number;
            if (!Expect("]")) {
                return false;
            }
            if (index < 0.0f || index >= 4.0f || index != std::floor(index)) {
                return Fail("params index must be 0..3");
            }
            out.op = ExprOp::Param;
            out.type = Type::Vec4;
            out.param = u32(index);
        } else if (TypeFromName(name, out.type) && Symbol("(")) {
            if (!Construct(name, out)) {
                return false;
            }
        } else if (Symbol("(")) {
            if (!Function(name, out)) {
                return false;
            }
        } else {
            const auto it = locals_.find(name);
            if (it == locals_.end()) {
                return Fail("unknown name '" + name + "'");
            }
            out.op = ExprOp::Local;
            out.type = it->second.type;
            out.local = it->second.slot;
        }
        return Postfix(out);
    }

    bool Postfix(Expr& out) {
        while (Symbol(".")) {
            Take();
            Expr swizzled;
            swizzled.op = ExprOp::Swizzle;
            if (out.type == Type::Float) {
                return Fail("a float has no swizzle");
            }
            if (!Swizzle(swizzled.swizzle, swizzled.swizzle_size)) {
                return false;
            }
            if (swizzled.swizzle_size > Components(out.type)) {
                return Fail("swizzle component out of range");
            }
            for (u8 i = 0; i < swizzled.swizzle_size; ++i) {
                if (swizzled.swizzle[i] >= Components(out.type)) {
                    return Fail("swizzle component out of range");
                }
            }
            swizzled.type = TypeFromComponents(swizzled.swizzle_size);
            swizzled.args.push_back(std::move(out));
            out = std::move(swizzled);
        }
        return true;
    }

    bool Arguments(std::vector<Expr>& args) {
        if (!Expect("(")) {
            return false;
        }
        if (!Symbol(")")) {
            while (true) {
                Expr arg;
                if (!Expression(arg)) {
                    return false;
                }
                args.push_back(std::move(arg));
                if (!Symbol(",")) {
                    break;
                }
                Take();
            }
        }
        return Expect(")");
    }

    bool Construct(const std::string& name, Expr& out) {
        Type type{};
        TypeFromName(name, type);
        std::vector<Expr> args;
        if (!Arguments(args)) {
            return false;
        }
        if (type == Type::Float) {
            if (args.size() != 1 || args[0].type != Type::Float) {
                return Fail("float() takes one float");
            }
            out = std::move(args[0]);
            return true;
        }
        u32 components = 0;
        for (const auto& arg : args) {
            components += Components(arg.type);
        }
        out.op = ExprOp::Construct;
        out.type = type;
        out.args = std::move(args);
        if (Components(type) == 1) {
            return true;
        }
        if (components != Components(type)) {
            return Fail(std::string(name) + "() needs " +
                        std::to_string(Components(type)) + " components");
        }
        return true;
    }

    bool Function(const std::string& name, Expr& out) {
        std::vector<Expr> args;
        if (!Arguments(args)) {
            return false;
        }
        if (name == "sin" || name == "cos" || name == "abs" || name == "sqrt" || name == "floor" ||
            name == "fract") {
            const Call call = name == "sin" ? Call::Sin
                              : name == "cos" ? Call::Cos
                              : name == "abs" ? Call::Abs
                              : name == "sqrt" ? Call::Sqrt
                              : name == "floor" ? Call::Floor
                                                : Call::Fract;
            if (args.size() != 1) {
                return Fail(name + "() takes one argument");
            }
            out.op = ExprOp::Call;
            out.type = args[0].type;
            out.call = call;
            out.args = std::move(args);
            return true;
        }
        if (name == "dot") {
            if (args.size() != 2 || args[0].type != args[1].type ||
                args[0].type == Type::Float) {
                return Fail("dot() takes two vectors of the same size");
            }
            out.op = ExprOp::Call;
            out.type = Type::Float;
            out.call = Call::Dot;
            out.args = std::move(args);
            return true;
        }
        if (name == "length" || name == "normalize") {
            if (args.size() != 1 || args[0].type == Type::Float) {
                return Fail(name + "() takes one vector");
            }
            out.op = ExprOp::Call;
            out.type = name == "length" ? Type::Float : args[0].type;
            out.call = name == "length" ? Call::Length : Call::Normalize;
            out.args = std::move(args);
            return true;
        }
        if (name == "min" || name == "max") {
            if (args.size() != 2 || args[0].type != args[1].type) {
                return Fail(name + "() takes two values of the same type");
            }
            out.op = ExprOp::Call;
            out.type = args[0].type;
            out.call = name == "min" ? Call::Min : Call::Max;
            out.args = std::move(args);
            return true;
        }
        if (name == "mix") {
            if (args.size() != 3 || args[0].type != args[1].type ||
                (args[2].type != Type::Float && args[2].type != args[0].type)) {
                return Fail("mix() takes two equal values and a float or the same vector");
            }
            out.op = ExprOp::Call;
            out.type = args[0].type;
            out.call = Call::Mix;
            out.args = std::move(args);
            return true;
        }
        if (name == "clamp") {
            if (args.size() != 3 || args[0].type != args[1].type ||
                args[0].type != args[2].type) {
                return Fail("clamp() takes three values of the same type");
            }
            out.op = ExprOp::Call;
            out.type = args[0].type;
            out.call = Call::Clamp;
            out.args = std::move(args);
            return true;
        }
        return Fail("unknown function '" + name + "'");
    }

    Program& program_;
    std::array<float, 16> params_{};
    std::vector<Token> tokens_;
    size_t current_{};
    u32 next_local_{};
    u32 depth_{};
    std::unordered_map<std::string, Local> locals_;
    std::string error_;
    std::string where_;
};

bool ReadFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return false;
    }
    std::ostringstream stream;
    stream << file.rdbuf();
    out = stream.str();
    return true;
}

std::string HexHashName(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    constexpr std::string_view suffix = ".vs.inject.glsl";
    if (name.size() <= suffix.size() ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return {};
    }
    return name.substr(0, name.size() - suffix.size());
}

struct Item {
    std::filesystem::path path;
    std::filesystem::file_time_type mtime;
    std::uintmax_t size = 0;
    u64 pgm_hash = 0;
};

struct Registry {
    std::mutex mutex;
    std::map<u64, std::shared_ptr<const Program>> programs;
    std::vector<std::shared_ptr<const Program>> retired;
    std::map<std::filesystem::path, Item> files;
    std::set<u64> reported_unsupported;
    std::chrono::steady_clock::time_point last_poll{};
    std::atomic<bool> scanned{false};
    std::atomic<bool> empty{true};
    /// Bumped whenever a program is replaced or dropped: the remembered pipeline selection of
    /// the render thread throws its slots away when this changes (hot reload of a file whose
    /// draws would otherwise stay on the remembered pipeline).
    std::atomic<u64> generation{0};
};

Registry& State() {
    static Registry state;
    return state;
}

std::vector<std::filesystem::path> ModFolders() {
    std::vector<std::filesystem::path> folders;
    if (runtime_mods_count != nullptr && runtime_mods_root != nullptr &&
        runtime_mods_enabled != nullptr && runtime_mods_folder != nullptr) {
        const int count = runtime_mods_count();
        for (int i = 0; i < count; ++i) {
            // A mod the manifest layer refused (API range, dependencies, conflicts) must not
            // inject shader code either; a GPU tool without that layer uses `enabled`.  A mod the
            // launcher already merged into the game files (`locked`, no mod.toml) keeps the old
            // enabled-only rule: its shaders/ are read here, not applied by the manifest layer.
            const bool locked = runtime_mods_locked != nullptr && runtime_mods_locked(i) != 0;
            if (!locked && (runtime_mods_usable ? !runtime_mods_usable(i)
                                                : !runtime_mods_enabled(i))) {
                continue;
            }
            const char* folder = runtime_mods_folder(i);
            if (folder != nullptr) {
                folders.emplace_back(std::filesystem::path{runtime_mods_root()} / folder);
            }
        }
        return folders;
    }
    const char* root = bb_env("BB_MODS_DIR");
    if (root == nullptr || root[0] == '\0') {
        return folders;
    }
    const std::filesystem::path base{root};
    std::error_code error;
    if (std::filesystem::is_directory(base / "shaders", error)) {
        folders.push_back(base);
        return folders;
    }
    if (!std::filesystem::is_directory(base, error)) {
        return folders;
    }
    for (const auto& entry : std::filesystem::directory_iterator{base, error}) {
        if (error) {
            break;
        }
        // A missing shaders/ in one mod must not stop the scan of the following mods.
        std::error_code entry_error;
        if (entry.is_directory(entry_error) &&
            std::filesystem::is_directory(entry.path() / "shaders", entry_error)) {
            folders.push_back(entry.path());
        }
    }
    return folders;
}

void ApplyMod(const std::filesystem::path& folder, Registry& state,
              std::map<std::filesystem::path, Item>& found, std::set<u64>& seen) {
    std::array<float, 16> params{};
    std::string manifest;
    if (ReadFile(folder / "mod.toml", manifest)) {
        (void)ReadParams(manifest, params);
    }
    std::error_code error;
    const std::filesystem::path shaders = folder / "shaders";
    if (!std::filesystem::is_directory(shaders, error)) {
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator{shaders, error}) {
        if (error) {
            return;
        }
        if (!entry.is_regular_file(error)) {
            continue;
        }
        const std::string hash_text = HexHashName(entry.path());
        if (hash_text.empty()) {
            continue;
        }
        u64 hash = 0;
        const std::string hex = hash_text.starts_with("0x") ? hash_text.substr(2) : hash_text;
        if (hex.size() <= 16) {
            char* end = nullptr;
            hash = std::strtoull(hex.c_str(), &end, 16);
            if (end == hex.c_str() || *end != '\0') {
                hash = 0;
            }
        }
        if (hash == 0 && hash_text.starts_with("@")) {
            // @grass.vs.inject.glsl: the game profile says which program "grass" is, so the mod
            // has no hash of its own (docs/MODDING.md). This is the only place a mod's file name
            // becomes a program hash; the translator below still sees a hash only.
            if (!Game::ResolveShaderAlias(std::string_view(hash_text).substr(1), "vs", hash)) {
                std::printf("Mod shader inject: %s: the game profile has no render.%s_vs or "
                            "render.%s hash\n",
                            entry.path().c_str(), hash_text.c_str() + 1, hash_text.c_str() + 1);
                continue;
            }
        }
        if (hash == 0) {
            std::printf("Mod shader inject: %s: the file name is not a program hash\n",
                        entry.path().c_str());
            continue;
        }
        Item item;
        item.path = entry.path();
        item.mtime = std::filesystem::last_write_time(entry.path(), error);
        if (error) {
            continue;
        }
        item.size = entry.file_size(error);
        if (error) {
            continue;
        }
        item.pgm_hash = hash;
        found[item.path] = item;
        seen.insert(hash);

        const auto old_file = state.files.find(item.path);
        const auto old_program = state.programs.find(hash);
        if (old_file != state.files.end() && old_program != state.programs.end() &&
            old_file->second.mtime == item.mtime && old_file->second.size == item.size &&
            old_program->second->params == params) {
            continue; // unchanged: the AST stays
        }
        std::string source;
        const auto keep_error = [&](std::string_view message) {
            // The file is known but unusable: drop the old AST so the previous injection does
            // not keep running, and remember the failure under this file's mtime/size.
            auto failed = std::make_shared<Program>();
            failed->present = true;
            failed->path = item.path.string();
            failed->hash = SourceHash(std::string_view{}, params);
            failed->params = params;
            failed->error = std::string(message);
            std::printf("Mod shader inject: %.*s\n", static_cast<int>(message.size()),
                        message.data());
            if (old_program != state.programs.end()) {
                state.retired.push_back(old_program->second);
                state.programs.erase(old_program);
            }
            state.programs.emplace(hash, std::move(failed));
            state.generation.fetch_add(1, std::memory_order_release);
        };
        if (!ReadFile(item.path, source)) {
            keep_error("cannot read " + item.path.string());
            continue;
        }
        if (source.size() > MaxSourceBytes) {
            keep_error(item.path.string() + ": source is larger than " +
                       std::to_string(MaxSourceBytes) + " bytes");
            continue;
        }
        auto program = std::make_shared<Program>();
        std::string parse_error;
        program->path = item.path.string();
        program->hash = SourceHash(source, params);
        Program parsed;
        parsed.params = params;
        parsed.path = program->path;
        if (!Parse(source, params, parsed, parse_error)) {
            program->present = true;
            program->valid = false;
            program->params = params;
            program->error = parse_error;
            std::printf("Mod shader inject: %s: %s\n", item.path.c_str(), parse_error.c_str());
        } else {
            *program = std::move(parsed);
            // Parse() clears its target: the file the injection came from is kept here for the
            // diagnostics and for the tests.
            program->path = item.path.string();
        }
        if (old_program != state.programs.end()) {
            state.retired.push_back(old_program->second);
            state.programs.erase(old_program);
        }
        state.programs.emplace(hash, std::move(program));
        state.generation.fetch_add(1, std::memory_order_release);
    }
}

void Scan(Registry& state, bool log) {
    std::map<std::filesystem::path, Item> found;
    std::set<u64> seen;
    for (const auto& folder : ModFolders()) {
        ApplyMod(folder, state, found, seen);
    }
    // A deleted file: its program stops being found. The object is kept alive for lookups that
    // already hold its pointer.
    for (auto it = state.programs.begin(); it != state.programs.end();) {
        if (seen.contains(it->first)) {
            ++it;
            continue;
        }
        state.retired.push_back(it->second);
        it = state.programs.erase(it);
        state.generation.fetch_add(1, std::memory_order_release);
    }
    if (log) {
        for (const auto& [path, item] : found) {
            const auto old = state.files.find(path);
            if (old == state.files.end() || old->second.mtime != item.mtime ||
                old->second.size != item.size) {
                std::printf("Mod shader inject: loaded %s (program %016llx)\n", path.c_str(),
                            static_cast<unsigned long long>(item.pgm_hash));
            }
        }
    }
    state.files = std::move(found);
    state.empty.store(state.programs.empty(), std::memory_order_relaxed);
    state.scanned = true;
}

} // namespace

bool Parse(std::string_view source, std::array<float, 16> params, Program& program,
           std::string& error) {
    program = {};
    program.present = true;
    program.params = params;
    program.hash = SourceHash(source, params);
    Parser parser{source, params, program};
    if (!parser.Run()) {
        error = parser.Error();
        program.error = error;
        program.valid = false;
        program.statements.clear();
        return false;
    }
    error.clear();
    return true;
}

bool ReadParams(std::string_view manifest, std::array<float, 16>& params) {
    params.fill(0.0f);
    const size_t section = manifest.find("[shader_inject]");
    if (section == std::string_view::npos) {
        return false;
    }
    size_t end = manifest.find("\n[", section + 1);
    if (end != std::string_view::npos) {
        ++end; // the next section's own bracket
    } else {
        end = manifest.size();
    }
    const std::string_view body = manifest.substr(section, end - section);
    const size_t key = body.find("params");
    if (key == std::string_view::npos) {
        return false;
    }
    const size_t open = body.find('[', key);
    const size_t close = body.find(']', open == std::string_view::npos ? key : open);
    if (open == std::string_view::npos || close == std::string_view::npos) {
        return false;
    }
    const char* cursor = body.data() + open + 1;
    const char* limit = body.data() + close;
    u32 index = 0;
    while (cursor < limit && index < params.size()) {
        while (cursor < limit && (std::isspace(static_cast<unsigned char>(*cursor)) ||
                                  *cursor == ',')) {
            ++cursor;
        }
        if (cursor >= limit) {
            break;
        }
        char* next = nullptr;
        const float value = std::strtof(cursor, &next);
        if (next == cursor) {
            return false;
        }
        params[index++] = value;
        cursor = next;
    }
    return index != 0;
}

bool Active() {
    return std::strcmp(bb_shader_v2_mode(), "on") == 0;
}

const Program* Find(u64 pgm_hash) {
    Registry& state = State();
    std::scoped_lock lock{state.mutex};
    if (!state.scanned) {
        Scan(state, true);
    }
    const auto it = state.programs.find(pgm_hash);
    return it == state.programs.end() ? nullptr : it->second.get();
}

bool Empty() {
    return State().empty.load(std::memory_order_relaxed);
}

u64 Generation() {
    return State().generation.load(std::memory_order_acquire);
}

void Poll() {
    Registry& state = State();
    if (state.empty.load(std::memory_order_relaxed) &&
        state.scanned.load(std::memory_order_relaxed)) {
        // Nothing is loaded, but a file may appear at runtime: probe rarely and still let the
        // 400 ms throttle below decide when the directory is actually read.
        static std::atomic<u32> probes{0};
        if ((probes.fetch_add(1, std::memory_order_relaxed) & 63u) != 0) {
            return;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    {
        std::scoped_lock lock{state.mutex};
        if (now - state.last_poll < PollInterval) {
            return;
        }
        state.last_poll = now;
        Scan(state, true);
    }
}

float Seconds() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
}

u64 StageState(const Program* program, u64 state) {
    if (program == nullptr || !program->valid) {
        return state;
    }
    u64 hash = state;
    hash ^= program->hash + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
    return hash;
}

void ReportUnsupported(u64 pgm_hash) {
    if (Active()) {
        return;
    }
    if (pgm_hash == 0) {
        // The caller's one-time notice: which programs have an injection at all, while the old
        // path or a v2 comparison mode runs. Find(0) performs the first scan.
        (void)Find(0);
        Registry& state = State();
        std::scoped_lock lock{state.mutex};
        if (state.programs.empty() || !state.reported_unsupported.insert(0).second) {
            return;
        }
        std::printf("Mod shader inject: %zu injection(s) loaded, but injections need "
                    "BB_SHADER_V2=on\n",
                    state.programs.size());
        return;
    }
    const Program* program = Find(pgm_hash);
    if (program == nullptr) {
        return;
    }
    Registry& state = State();
    std::scoped_lock lock{state.mutex};
    if (!state.reported_unsupported.insert(pgm_hash).second) {
        return;
    }
    std::printf("Mod shader inject: program %016llx has an injection, but injections need "
                "BB_SHADER_V2=on\n",
                static_cast<unsigned long long>(pgm_hash));
}

} // namespace GcnV2::Inject
