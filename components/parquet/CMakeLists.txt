idf_component_register(
    SRCS
        "src/pqw_column.c"
        "src/pqw_crc32.c"
        "src/pqw_footer.c"
        "src/pqw_log.c"
        "src/pqw_posix.c"
        "src/pqw_ring.c"
        "src/pqw_snappy.c"
        "src/pqw_stdio.c"
        "src/pqw_thrift.c"
        "src/pqw_writer.c"
        "src/pqr_alp.c"
        "src/pqr_brotli.c"
        "src/pqr_brotli_tables.c"
        "src/pqr_codec.c"
        "src/pqr_column.c"
        "src/pqr_inflate.c"
        "src/pqr_flash.c"
        "src/pqr_parallel.c"
        "src/pqr_posix.c"
        "src/pqr_reader.c"
        "src/pqr_rle.c"
        "src/pqr_stdio.c"
        "src/pqr_thrift.c"
        "src/pqr_zstd.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    LDFRAGMENTS "linker.lf"
    REQUIRES esp_partition
    PRIV_REQUIRES fatfs
)

target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wall -Wextra -Wshadow -Werror)

if(DEFINED ENV{PQ_UBSAN})
    target_compile_options(${COMPONENT_LIB} PRIVATE -fsanitize=undefined -fno-sanitize=shift-base)
endif()

if(CONFIG_IDF_TARGET_ESP32S3)
    target_compile_options(${COMPONENT_LIB} PRIVATE -mno-strict-align)
endif()
