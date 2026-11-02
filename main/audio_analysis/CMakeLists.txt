idf_component_register(SRCS "audio_analysis.c"
                       INCLUDE_DIRS ".")

# Hot DSP loop: -O2 regardless of the project-wide -Og/-Os (small code-size cost).
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
