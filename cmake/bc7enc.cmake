# bc7enc, the BC7 encoder kin_pack compresses textures with (tools/kin_pack/texture_encode.cpp), and its decoder, which
# it compares them with the images by. Tools only: nothing of it goes into a game. Four files of a repository whose archive
# also holds a 39 MB compiler, so they are fetched one by one, at one commit and by their hashes.
# FETCHCONTENT_SOURCE_DIR_BC7ENC names a folder that already has them.
set(FETCHCONTENT_SOURCE_DIR_BC7ENC "" CACHE PATH "A folder with bc7enc's files, instead of fetching them")
if(FETCHCONTENT_SOURCE_DIR_BC7ENC)
    set(bc7enc_SOURCE_DIR "${FETCHCONTENT_SOURCE_DIR_BC7ENC}")
else()
    set(bc7enc_SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/bc7enc-src")
    set(_bc7enc_commit b9438627eef73a1157e84201b6fa6eb2ffd6d9f0)
    foreach(_bc7enc_file IN ITEMS
            "bc7enc.cpp|b90444a091530a13c61fa6375583fcc9bc9ca47e474fd71f818876de68c1b581"
            "bc7enc.h|f40f4a956ed6a8845b7909e83831de09512424408b32ca29551bf49aee2fecf6"
            "bc7decomp.cpp|cfbe156926ebd96443b4407a9da1b5b7a424fdf989fedca3cf2fd0515e0c368a"
            "bc7decomp.h|cbba8778640e0021f55ca686b6bc19e6960032539084c70af698922b05c5b242")
        string(REPLACE "|" ";" _bc7enc_file "${_bc7enc_file}")
        list(GET _bc7enc_file 0 _bc7enc_name)
        list(GET _bc7enc_file 1 _bc7enc_hash)
        # (Not downloaded again where it is there and its hash is right.)
        file(DOWNLOAD "https://raw.githubusercontent.com/richgel999/bc7enc_rdo/${_bc7enc_commit}/${_bc7enc_name}"
            "${bc7enc_SOURCE_DIR}/${_bc7enc_name}" EXPECTED_HASH "SHA256=${_bc7enc_hash}" TLS_VERIFY ON)
    endforeach()
endif()
