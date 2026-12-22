// The one miniz call of the shader scanner, over the host's zlib (the host tools only; the game
// build links miniz itself and does not compile the scanner).
#pragma once

#include <zlib.h>

typedef uLong mz_ulong;
#define MZ_OK Z_OK
inline int mz_uncompress(unsigned char* dest, mz_ulong* dest_len, const unsigned char* source,
                         mz_ulong source_len) {
    return uncompress(dest, dest_len, source, source_len);
}
