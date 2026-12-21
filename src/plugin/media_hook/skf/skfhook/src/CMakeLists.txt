find_package(OpenColorIO CONFIG REQUIRED)

SET(LINK_DEPS
	OpenColorIO::OpenColorIO
	xstudio::media_hook
	xstudio::utility
	xstudio::module
)

create_plugin_with_alias(skfhook xstudio::media_hook::skfhook ${XSTUDIO_GLOBAL_VERSION}  "${LINK_DEPS}")

set(SKF_MEDIA_HOOK_JSON_DEFAULT "" CACHE STRING
    "Registry file the SKF media hook reads when SKF_MEDIA_HOOK_JSON is not set")
if(SKF_MEDIA_HOOK_JSON_DEFAULT)
    target_compile_definitions(skfhook PRIVATE
        SKF_MEDIA_HOOK_JSON_DEFAULT="${SKF_MEDIA_HOOK_JSON_DEFAULT}")
endif()
