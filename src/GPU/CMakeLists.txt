add_library (datastore_gpu_cudf STATIC
    Cudf.cu
    CudfGroupBy.cu
    CucoGroupBy.cu
    OffsetsKernels.cu
)

gpu_island_target (datastore_gpu_cudf)
# cuco asks for device lambdas.
set_source_files_properties (CucoGroupBy.cu TARGET_DIRECTORY datastore_gpu_cudf PROPERTIES COMPILE_OPTIONS "--expt-extended-lambda")

target_include_directories (datastore_gpu_cudf SYSTEM PRIVATE
    "${Datastore_SOURCE_DIR}/src"
    "${CONFIG_INCLUDE_PATH}"
)

target_link_libraries (datastore_gpu_cudf PRIVATE
    ch_contrib::cudf
    ch_contrib::cuco
    ch_contrib::rmm
    ch_gpu::cudart
)
