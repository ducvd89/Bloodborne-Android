// The logger and assert of the GPU library, for the host tools (they do not link it).
#include <cstdio>
#include <cstdlib>
#include <string>

#include "common/logging/log.h"

void assert_fail_impl() {
    std::abort();
}

namespace Common::Log {
bool ShouldLog(Level level) {
    return level >= Level::warn;
}
void Write(std::string_view, Level, const char* file, int line, const char*,
           std::string&& message) {
    std::fprintf(stderr, "%s:%d: %s\n", file, line, message.c_str());
}
} // namespace Common::Log
