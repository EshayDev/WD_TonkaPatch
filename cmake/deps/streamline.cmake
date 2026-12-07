include_guard(GLOBAL)

# NVIDIA Streamline headers (MIT), pinned to a release tag and checked by hash.
# Only the headers are built in: the Streamline DLLs (sl.interposer.dll and its
# plugins) and the DLSS Frame Generation model are loaded at run time from the
# "streamline" folder next to the ASI.
set(STREAMLINE_TAG "v2.14.16")
set(STREAMLINE_URL "https://raw.githubusercontent.com/NVIDIA-RTX/Streamline/${STREAMLINE_TAG}")
set(STREAMLINE_DIR "${CMAKE_BINARY_DIR}/_deps/streamline-${STREAMLINE_TAG}")

set(STREAMLINE_FILES
    "license.txt|7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d"
    "include/sl.h|e1e81a7428d15b30db37587e9469bd68a56d630d820a4accec0aee3b17e157dd"
    "include/sl_struct.h|28deda67ea1a74371dd4f33ff4842b7db03b2db007001da6db06f6982297928d"
    "include/sl_consts.h|17de74afda2cb96204ff380464bed926f660d92015fe0304dff4e329509c88b9"
    "include/sl_version.h|2a43f565b45a07d4a4259dc61038ec93a7fb8ce7cb3509ea1fbeeb217f9a1ce8"
    "include/sl_result.h|2a0f6c12863bdc00b38910a5ec85d1f083c5671ee817a920afe626ac2a9100f7"
    "include/sl_appidentity.h|1337385ac9867d66fa6beb34c750e79aaf25a74a156a47e83f24937299dade87"
    "include/sl_device_wrappers.h|af7741305b1a468c3a83efaa2005ecd53d2ffd7aadb8ec6868c9dcb4a8a8e3a1"
    "include/sl_core_api.h|328dc3a2c1dee579c200ca97e2d5b1ec38c893be4ba2745ef5ad506af7172e81"
    "include/sl_core_types.h|f420cb052ce14489fc9fa0d933c3ed81a010deb01fa13b1aa8d45da1c5ba3234"
    "include/sl_dlss_g.h|1fc18cbe004e280df1f787276d08a1b28b8a8c4c65856fbaa659f56dff6a915d"
    "include/sl_reflex.h|3b623a1189e04a686384d224a58c4ad9974c4e6e3204077676f6ec529475164c"
    "include/sl_pcl.h|f43c5135fc8d5349ccd345e424f8cf1f61953a9f17e9897204b0741a3ab7b0fb"
)

foreach(entry IN LISTS STREAMLINE_FILES)
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 rel_path)
    list(GET parts 1 sha256)
    set(dest "${STREAMLINE_DIR}/${rel_path}")
    if(EXISTS "${dest}")
        file(SHA256 "${dest}" have)
        if(have STREQUAL sha256)
            continue()
        endif()
    endif()
    message(STATUS "Streamline: downloading ${rel_path}")
    file(DOWNLOAD "${STREAMLINE_URL}/${rel_path}" "${dest}"
        EXPECTED_HASH SHA256=${sha256}
        TLS_VERIFY ON
        STATUS dl_status
    )
    list(GET dl_status 0 dl_code)
    if(NOT dl_code EQUAL 0)
        list(GET dl_status 1 dl_msg)
        message(FATAL_ERROR "Streamline: failed to download ${rel_path}: ${dl_msg}")
    endif()
endforeach()

# sl_pcl.h aliases std::to_underlying (a function template) as a type under
# C++23, which does not compile; use its own fallback instead. The patched copy
# goes into a separate include directory so the hashed originals stay intact.
set(STREAMLINE_INCLUDE "${STREAMLINE_DIR}/patched")
file(MAKE_DIRECTORY "${STREAMLINE_INCLUDE}")
file(GLOB _sl_headers "${STREAMLINE_DIR}/include/*.h")
foreach(header IN LISTS _sl_headers)
    get_filename_component(name "${header}" NAME)
    if(name STREQUAL "sl_pcl.h")
        file(READ "${header}" text)
        string(REPLACE "#if __cplusplus == 202302L" "#if 0 // TonkaPatch: C++23 alias does not compile"
            text "${text}")
        file(WRITE "${STREAMLINE_DIR}/sl_pcl.patched.h" "${text}")
        set(header "${STREAMLINE_DIR}/sl_pcl.patched.h")
    endif()
    configure_file("${header}" "${STREAMLINE_INCLUDE}/${name}" COPYONLY)
endforeach()

add_library(Streamline::Headers INTERFACE IMPORTED GLOBAL)
set_target_properties(Streamline::Headers PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${STREAMLINE_INCLUDE}"
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${STREAMLINE_INCLUDE}"
)
set(STREAMLINE_LICENSE "${STREAMLINE_DIR}/license.txt" CACHE INTERNAL "")
