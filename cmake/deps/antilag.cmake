include_guard(GLOBAL)

# Header-only SDK. The implementation uses the already loaded Radeon driver.
set(ANTILAG_REV "390aa4a8c8655d0ae6e90079db2c85e103a96da3")
set(ANTILAG_DIR "${CMAKE_BINARY_DIR}/_deps/antilag2-${ANTILAG_REV}")
file(DOWNLOAD
    "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK/${ANTILAG_REV}/ffx_antilag2_dx12.h"
    "${ANTILAG_DIR}/ffx_antilag2_dx12.h"
    EXPECTED_HASH SHA256=0554c804cfb02442974b90cf1887031bfd18d41fba2054a2cd23c8ee65e6265f
    TLS_VERIFY ON
)

add_library(AntiLag2::Headers INTERFACE IMPORTED GLOBAL)
target_include_directories(AntiLag2::Headers SYSTEM INTERFACE "${ANTILAG_DIR}")
