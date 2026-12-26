# Copyright (c) 2026 Maho Engine contributors.
# miniaudio 0.11.21, https://github.com/mackron/miniaudio/tree/4a5b74bef029b3592c54b6048650ee5f972c1a48
# Single header with a local WinMM registry path spelling change. See LICENSE.miniaudio.txt.
add_library(maho_miniaudio_iface INTERFACE)
target_include_directories(maho_miniaudio_iface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/miniaudio")
add_library(Maho::ThirdParty::MiniAudio ALIAS maho_miniaudio_iface)
