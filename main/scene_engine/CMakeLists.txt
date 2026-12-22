idf_component_register(
    SRCS
        "palette.c"
        "scene_runtime.c"
        "scene_registry.c"
        "scene_engine.c"
        "scene_painting.c"
        "effects/effect_gradient_wave.c"
        "effects/effect_fireplace.c"
        "effects/effect_sparkle.c"
        "effects/effect_pulse.c"
        "effects/effect_painted.c"
        "effects/effect_audio_pulse.c"
        "effects/effect_audio_ripple.c"
        "effects/effect_audio_spectrum.c"
    INCLUDE_DIRS "."
    REQUIRES nanoleaf freertos nvs_flash esp_timer audio_engine
    PRIV_REQUIRES borealis
)
