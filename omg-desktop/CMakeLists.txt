cmake_minimum_required(VERSION 3.22)

if(APPLE)
    project(OMGDesktop VERSION 3.3.0 LANGUAGES CXX OBJCXX)
else()
    project(OMGDesktop VERSION 3.3.0 LANGUAGES CXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(APPLE)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

option(OMG_DESKTOP_BUILD_TESTS "Build OMG Desktop unit tests" ON)

if(MSVC)
    # Static CRT (/MT) so the resulting .exe is 100% standalone with zero DLL dependencies.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(OMG_CORE_SOURCES
    src/core/Utf8.h
    src/core/Json.h
    src/core/Json.cpp
    src/core/Crypto.h
    src/core/VncDes.cpp
    src/core/ZlibInflate.h
    src/core/ZlibInflate.cpp
    src/core/ConfigStore.h
    src/core/ConfigStore.cpp
    src/core/SyncGovernor.h
    src/core/SyncGovernor.cpp
    src/core/Keysyms.h
    src/core/Keysyms.cpp
    src/net/HttpClient.h
    src/net/GuacParser.h
    src/net/GuacParser.cpp
    src/net/GuacApi.h
    src/net/GuacApi.cpp
    src/net/GuacSession.h
    src/net/GuacSession.cpp
    src/net/RfbClient.h
    src/net/RfbClient.cpp
    src/render/Framebuffer.h
    src/render/Framebuffer.cpp
)

if(WIN32)
    list(APPEND OMG_CORE_SOURCES
        src/core/Crypto.cpp
        src/net/WinHttpClient.cpp
        src/render/ImageDecoderWin.cpp
    )
elseif(APPLE)
    list(APPEND OMG_CORE_SOURCES
        src/core/CryptoMac.mm
        src/net/MacHttpClient.mm
        src/render/ImageDecoderMac.mm
    )
endif()

add_library(omg_desktop_core STATIC ${OMG_CORE_SOURCES})

target_include_directories(omg_desktop_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(omg_desktop_core PUBLIC
    OMG_DESKTOP_VERSION="${PROJECT_VERSION}"
)

if(WIN32)
    target_compile_definitions(omg_desktop_core PUBLIC
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        WINVER=0x0A00
        _WIN32_WINNT=0x0A00
    )
    target_link_libraries(omg_desktop_core PUBLIC
        winhttp
        ws2_32
        crypt32
        bcrypt
        windowscodecs
        ole32
        shell32
    )
    if(MSVC)
        target_compile_options(omg_desktop_core PRIVATE
            /W4 /utf-8 /permissive- /Zc:__cplusplus
            $<$<CONFIG:Release>:/O2 /GL /Gy /Gw>
        )
        target_link_options(omg_desktop_core PUBLIC
            $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
        )
    endif()
elseif(APPLE)
    set_source_files_properties(
        src/core/CryptoMac.mm
        src/net/MacHttpClient.mm
        src/render/ImageDecoderMac.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc"
    )
    target_compile_options(omg_desktop_core PRIVATE -Wall -Wextra -O2)
    target_link_libraries(omg_desktop_core PUBLIC
        "-framework Foundation"
        "-framework CoreGraphics"
        "-framework ImageIO"
        "-framework Security"
    )
endif()

if(WIN32)
    add_executable(OMG-Desktop WIN32
        src/main.cpp
        src/render/D3D11Renderer.h
        src/render/D3D11Renderer.cpp
        src/ui/RemoteSession.h
        src/ui/Theme.h
        src/ui/KeyboardHook.h
        src/ui/KeyboardHook.cpp
        src/ui/ClipboardBridge.h
        src/ui/ClipboardBridge.cpp
        src/ui/MainWindow.h
        src/ui/MainWindow.cpp
        src/app.manifest
    )
    target_link_libraries(OMG-Desktop PRIVATE
        omg_desktop_core
        user32
        gdi32
        comctl32
        dwmapi
        d3d11
        dxgi
        d3dcompiler
    )
    if(MSVC)
        target_compile_options(OMG-Desktop PRIVATE
            /W4 /utf-8 /permissive- /Zc:__cplusplus
            $<$<CONFIG:Release>:/O2 /GL /Gy /Gw>
        )
        target_link_options(OMG-Desktop PRIVATE
            /MANIFEST:EMBED
            /SUBSYSTEM:WINDOWS
            $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
        )
    endif()
elseif(APPLE)
    add_executable(OMG-Desktop MACOSX_BUNDLE
        src/macos/MetalView.h
        src/macos/MetalView.mm
        src/macos/MacApp.mm
        src/ui/RemoteSession.h
    )
    set_source_files_properties(
        src/macos/MetalView.mm
        src/macos/MacApp.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc"
    )
    set_target_properties(OMG-Desktop PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/src/macos/Info.plist"
        OUTPUT_NAME "OMG-Desktop"
    )
    target_compile_options(OMG-Desktop PRIVATE -Wall -Wextra -O2)
    target_link_libraries(OMG-Desktop PRIVATE
        omg_desktop_core
        "-framework Cocoa"
        "-framework Metal"
        "-framework MetalKit"
        "-framework QuartzCore"
    )
endif()

if(OMG_DESKTOP_BUILD_TESTS)
    enable_testing()
    add_executable(omg_desktop_tests tests/test_main.cpp)
    target_link_libraries(omg_desktop_tests PRIVATE omg_desktop_core)
    if(MSVC)
        target_compile_options(omg_desktop_tests PRIVATE /W4 /utf-8 /permissive- /Zc:__cplusplus)
    else()
        target_compile_options(omg_desktop_tests PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME omg_desktop_tests COMMAND omg_desktop_tests)
endif()
