# Linux build: GCC or Clang, dependencies from the distribution (see README, "Linux").

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(doctest CONFIG REQUIRED)
pkg_check_modules(FDKAAC REQUIRED IMPORTED_TARGET fdk-aac)
pkg_check_modules(LINUXDEPS REQUIRED IMPORTED_TARGET
    libva libva-drm libdrm egl gbm libpipewire-0.3 libsystemd libavcodec libavutil)

add_library(recordion_options INTERFACE)
target_compile_options(recordion_options INTERFACE
    -Wall -Wextra -Wno-missing-field-initializers
    $<$<CONFIG:Release>:-O2>)
target_compile_definitions(recordion_options INTERFACE _GNU_SOURCE)

# The platform-neutral core, as on Windows minus the GPU, capture and Windows-only pieces.
add_library(recordion_core STATIC
    src/core/Clock_linux.cpp
    src/core/Event_linux.cpp
    src/core/FrameTimer_linux.cpp
    src/core/Hotkey.cpp
    src/core/Log.cpp
    src/core/Paths_linux.cpp
    src/core/Settings.cpp
    src/core/ThreadQos_linux.cpp
    src/core/Utf_linux.cpp
    src/mux/Bitstream.cpp
    src/mux/Mp4Writer.cpp
    src/buffer/ReplayBuffer.cpp
    src/output/FileNaming.cpp
    src/output/AsyncFileWriter_linux.cpp
    src/output/ClipSaver.cpp
    src/output/Recorder.cpp
    src/audio/AacEncoder.cpp
    src/detect/GameRules.cpp
    src/detect/Vdf.cpp
    src/gpu/Size.cpp
)
target_include_directories(recordion_core PUBLIC src)
target_link_libraries(recordion_core
    PUBLIC recordion_options
    PRIVATE nlohmann_json::nlohmann_json PkgConfig::FDKAAC)

configure_file(src/app/Version.h.in ${CMAKE_BINARY_DIR}/generated/Version.h @ONLY)

# The Linux platform layer: PipeWire audio and screen capture through the desktop portal, VA-API
# conversion and encoding, and the session that ties them to the replay buffer.
add_library(recordion_linux STATIC
    src/audio/AudioPipeline.cpp
    src/audio/PipeWireSource.cpp
    src/linux/DesktopIntegration.cpp
    src/linux/EventLoop.cpp
    src/linux/GameWatcher.cpp
    src/linux/GlobalShortcuts.cpp
    src/linux/LinuxSession.cpp
    src/linux/Notifications.cpp
    src/linux/Portal.cpp
    src/linux/PortalCapture.cpp
    src/linux/SyntheticSource.cpp
    src/linux/Tray.cpp
    src/linux/VaDevice.cpp
    src/linux/VaapiEncoder.cpp
)
target_link_libraries(recordion_linux PUBLIC recordion_core PkgConfig::LINUXDEPS)
target_include_directories(recordion_linux PUBLIC ${CMAKE_BINARY_DIR}/generated)

add_executable(recordion
    src/linux/main_linux.cpp
    src/linux/LinuxApp.cpp
    src/linux/LinuxBench.cpp
)
target_link_libraries(recordion PRIVATE recordion_linux nlohmann_json::nlohmann_json)

enable_testing()
add_executable(recordion_tests
    tests/test_main.cpp
    tests/test_hotkey.cpp
    tests/test_settings.cpp
    tests/test_bitstream.cpp
    tests/test_mp4.cpp
    tests/test_naming.cpp
    tests/test_replay_buffer.cpp
    tests/test_file_writer.cpp
    tests/test_audio.cpp
    tests/test_detect.cpp
    tests/test_linux.cpp
)
target_link_libraries(recordion_tests PRIVATE recordion_linux doctest::doctest)
target_compile_definitions(recordion_tests PRIVATE RECORDION_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")
find_program(FFPROBE_EXE ffprobe)
find_program(FFMPEG_EXE ffmpeg)
if(FFPROBE_EXE AND FFMPEG_EXE)
    target_compile_definitions(recordion_tests PRIVATE RECORDION_FFPROBE="${FFPROBE_EXE}" RECORDION_FFMPEG="${FFMPEG_EXE}")
endif()
add_test(NAME recordion_tests COMMAND recordion_tests)
