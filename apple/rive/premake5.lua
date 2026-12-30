-- Apple Rive runtime build entry point.
-- Keep this separate from android/rive/premake5.lua: the latter forces
-- Android-specific ABI flags and RIVE_ANDROID definitions.
local RIVE_RUNTIME = path.getabsolute('../../ViroRenderer/rive-runtime')

dofile(RIVE_RUNTIME .. '/build/rive_build_config.lua')

-- Keep Rive symbols private to ViroKit, matching the Android integration.
buildoptions({ '-fvisibility=hidden', '-fvisibility-inlines-hidden' })

-- This project set includes Rive's native Metal renderer and its generated
-- platform-specific metallib. The build_rive.sh caller selects ios or xros.
dofile(RIVE_RUNTIME .. '/renderer/premake5_pls_renderer.lua')
dofile(RIVE_RUNTIME .. '/premake5_v2.lua')
