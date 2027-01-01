cmake_minimum_required(VERSION 3.22)

set(OMG_DESKTOP_VERSION_VALUE "3.2.1" CACHE STRING "OpenMobileGuac Desktop version (MAJOR.MINOR.PATCH)")

if(APPLE)
    project(OMGDesktop VERSION ${OMG_DESKTOP_VERSION_VALUE} LANGUAGES CXX OBJCXX)
else()
    project(OMGDesktop VERSION ${OMG_DESKTOP_VERSION_VALUE} LANGUAGES CXX)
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

set(OMG_VER_MAJOR ${PROJECT_VERSION_MAJOR})
set(OMG_VER_MINOR ${PROJECT_VERSION_MINOR})
set(OMG_VER_PATCH ${PROJECT_VERSION_PATCH})

set(OMG_CORE_SOURCES
    src/core/Utf8.h
    src/core/SecureString.h
    src/core/DiagnosticLog.h
    src/core/DiagnosticLog.cpp
    src/core/GuacStatus.h
    src/core/CredentialPrompt.h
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
        advapi32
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
            /W4 /utf-8 /permissive- /Zc:__cplusplus /GUARD:CF
            $<$<CONFIG:Release>:/O2 /Gy /Gw>
        )
    endif()
elseif(APPLE)
    set_source_files_properties(
        src/core/CryptoMac.mm
        src/net/MacHttpClient.mm
        src/render/ImageDecoderMac.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc"
    )
    target_compile_options(omg_desktop_core PRIVATE
        -Wall -Wextra -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2
    )
    target_link_libraries(omg_desktop_core PUBLIC
        "-framework Foundation"
        "-framework CoreGraphics"
        "-framework ImageIO"
        "-framework Security"
    )
endif()

if(WIN32)
    set(OMG_ICO_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/omg-desktop.ico")
    configure_file(src/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
    configure_file(src/app.manifest.in "${CMAKE_CURRENT_BINARY_DIR}/app.manifest" @ONLY)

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
        "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
        "${CMAKE_CURRENT_BINARY_DIR}/app.manifest"
    )
    target_link_libraries(OMG-Desktop PRIVATE
        omg_desktop_core
        user32
        gdi32
        gdiplus
        comctl32
        dwmapi
        uxtheme
        d3d11
        dxgi
        d3dcompiler
    )
    if(MSVC)
        target_compile_options(OMG-Desktop PRIVATE
            /W4 /utf-8 /permissive- /Zc:__cplusplus /GUARD:CF
            $<$<CONFIG:Release>:/O2 /Gy /Gw>
        )
        target_link_options(OMG-Desktop PRIVATE
            /MANIFEST:EMBED
            /SUBSYSTEM:WINDOWS
            /GUARD:CF
            /DYNAMICBASE
            /NXCOMPAT
            $<$<NOT:$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>>:/HIGHENTROPYVA>
            $<$<STREQUAL:${CMAKE_VS_PLATFORM_NAME},x64>:/CETCOMPAT>
            $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
        )
    endif()
elseif(APPLE)
    configure_file(src/macos/Info.plist.in "${CMAKE_CURRENT_BINARY_DIR}/Info.plist" @ONLY)
    set(OMG_ICNS "${CMAKE_CURRENT_SOURCE_DIR}/assets/OMG-Desktop.icns")
    set_source_files_properties("${OMG_ICNS}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")

    add_executable(OMG-Desktop MACOSX_BUNDLE
        src/macos/MetalView.h
        src/macos/MetalView.mm
        src/macos/MacApp.mm
        src/ui/RemoteSession.h
        "${OMG_ICNS}"
    )
    set_source_files_properties(
        src/macos/MetalView.mm
        src/macos/MacApp.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc"
    )
    set_target_properties(OMG-Desktop PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
        OUTPUT_NAME "OMG-Desktop"
    )
    target_compile_options(OMG-Desktop PRIVATE
        -Wall -Wextra -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2
    )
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
        target_compile_options(omg_desktop_tests PRIVATE /W4 /utf-8 /permissive- /Zc:__cplusplus /GUARD:CF)
        target_link_options(omg_desktop_tests PRIVATE
            /GUARD:CF
            /DYNAMICBASE
            /NXCOMPAT
            $<$<NOT:$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>>:/HIGHENTROPYVA>
            $<$<STREQUAL:${CMAKE_VS_PLATFORM_NAME},x64>:/CETCOMPAT>
        )
    else()
        target_compile_options(omg_desktop_tests PRIVATE
            -Wall -Wextra -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2
        )
    endif()
    add_test(NAME omg_desktop_tests COMMAND omg_desktop_tests)
endif()
