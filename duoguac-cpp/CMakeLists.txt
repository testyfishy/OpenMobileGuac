cmake_minimum_required(VERSION 3.20)

project(DuoGuac VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

option(DUOGUAC_BUILD_TESTS "Build DuoGuac unit tests" ON)
option(DUOGUAC_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network WebSockets Multimedia)

add_library(duoguac_core STATIC
    src/core/AppLogger.cpp
    src/core/AppLogger.h
    src/core/CredentialStore.cpp
    src/core/CredentialStore.h
    src/core/GuacAuthClient.cpp
    src/core/GuacAuthClient.h
    src/core/GuacInstruction.h
    src/core/GuacKeysyms.cpp
    src/core/GuacKeysyms.h
    src/core/GuacModels.cpp
    src/core/GuacModels.h
    src/core/GuacParser.cpp
    src/core/GuacParser.h
    src/core/GuacStatus.h
    src/core/GuacTlsPinStore.cpp
    src/core/GuacTlsPinStore.h
    src/core/GuacTunnel.cpp
    src/core/GuacTunnel.h
    src/core/GuacUrl.cpp
    src/core/GuacUrl.h
    src/core/ProfileStore.cpp
    src/core/ProfileStore.h
    src/session/SyncGovernor.cpp
    src/session/SyncGovernor.h
)

target_include_directories(duoguac_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(duoguac_core
    PUBLIC
        Qt6::Core
        Qt6::Network
        Qt6::WebSockets
)

target_compile_options(duoguac_core
    PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
        $<$<AND:$<BOOL:${DUOGUAC_ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>
)
if(DUOGUAC_ENABLE_SANITIZERS AND NOT MSVC)
    target_link_options(duoguac_core PUBLIC -fsanitize=address,undefined)
endif()

add_library(duoguac_session STATIC
    src/session/CursorClassifier.cpp
    src/session/CursorClassifier.h
    src/session/DamageTracker.cpp
    src/session/DamageTracker.h
    src/session/GuacAudioPlayer.cpp
    src/session/GuacAudioPlayer.h
    src/session/GuacClient.cpp
    src/session/GuacClient.h
    src/session/GuacDisplay.cpp
    src/session/GuacDisplay.h
    src/session/GuacLayer.cpp
    src/session/GuacLayer.h
    src/session/InputCoalescer.cpp
    src/session/InputCoalescer.h
    src/session/PredictiveEcho.cpp
    src/session/PredictiveEcho.h
    src/session/RawAudioFormat.h
)

target_include_directories(duoguac_session
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(duoguac_session
    PUBLIC
        duoguac_core
        Qt6::Gui
        Qt6::Multimedia
)

target_compile_options(duoguac_session
    PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
        $<$<AND:$<BOOL:${DUOGUAC_ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>
)

add_library(duoguac_ui STATIC
    src/ui/ControlDeckWidget.cpp
    src/ui/ControlDeckWidget.h
    src/ui/DualScreenManager.cpp
    src/ui/DualScreenManager.h
    src/ui/HapticFeedback.cpp
    src/ui/HapticFeedback.h
    src/ui/RemoteDisplayWidget.cpp
    src/ui/RemoteDisplayWidget.h
    src/ui/SessionManager.cpp
    src/ui/SessionManager.h
    src/ui/TouchKeyboardWidget.cpp
    src/ui/TouchKeyboardWidget.h
    src/ui/TrackpadWidget.cpp
    src/ui/TrackpadWidget.h
    src/ui/ViewportModel.cpp
    src/ui/ViewportModel.h
    src/ui/VisualToggleCard.cpp
    src/ui/VisualToggleCard.h
    src/ui/VoiceDictator.cpp
    src/ui/VoiceDictator.h
)

target_include_directories(duoguac_ui
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(duoguac_ui
    PUBLIC
        duoguac_session
        Qt6::Widgets
)

target_compile_options(duoguac_ui
    PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
        $<$<AND:$<BOOL:${DUOGUAC_ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>
)

add_executable(duoguac
    src/main.cpp
)

target_link_libraries(duoguac
    PRIVATE
        duoguac_ui
)

target_compile_options(duoguac
    PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
        $<$<AND:$<BOOL:${DUOGUAC_ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>
)
if(DUOGUAC_ENABLE_SANITIZERS AND NOT MSVC)
    target_link_options(duoguac PRIVATE -fsanitize=address,undefined)
endif()

if(DUOGUAC_BUILD_TESTS)
    enable_testing()
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_subdirectory(tests)
endif()
