cmake_minimum_required(VERSION 3.20)

project(Tekken8FpsUnlocker VERSION 1.0.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Tekken8FpsUnlocker must be built for 64-bit Windows")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link the C runtime statically so the plugin has no redistributable dependencies.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# --- MinHook (vendored) ---------------------------------------------------------------------------
add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)

# --- Plugin ---------------------------------------------------------------------------------------
add_library(Tekken8FpsUnlocker SHARED
    src/config.cpp
    src/fps_unlocker.cpp
    src/interpolation.cpp
    src/log.cpp
    src/main.cpp
    src/scanner.cpp
)
target_link_libraries(Tekken8FpsUnlocker PRIVATE minhook)
target_compile_definitions(Tekken8FpsUnlocker PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
if(MSVC)
    target_compile_options(Tekken8FpsUnlocker PRIVATE /W4 /permissive- /EHsc)
endif()
set_target_properties(Tekken8FpsUnlocker PROPERTIES
    PREFIX ""
    SUFFIX ".asi"
)

# --- Developer tool: verifies the signatures against a game executable on disk -----------------------
add_executable(sigcheck tools/sigcheck.cpp src/scanner.cpp)
target_include_directories(sigcheck PRIVATE src)
target_compile_definitions(sigcheck PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
if(MSVC)
    target_compile_options(sigcheck PRIVATE /W4 /permissive- /EHsc)
endif()

# --- Tests ----------------------------------------------------------------------------------------
enable_testing()
add_executable(math_test tests/math_test.cpp)
target_include_directories(math_test PRIVATE src)
add_test(NAME math_test COMMAND math_test)

# Loads the plugin into a fake game and checks simulation speed and interpolation end to end.
add_executable(mock_game tests/mock_game.cpp)
target_include_directories(mock_game PRIVATE src)
target_compile_definitions(mock_game PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
if(MSVC)
    # The hand-assembled fake game code has to live in the code section.
    target_link_options(mock_game PRIVATE /MERGE:.stub=.text /IGNORE:4254)
endif()
add_dependencies(mock_game Tekken8FpsUnlocker)
add_test(NAME mock_game COMMAND mock_game $<TARGET_FILE:Tekken8FpsUnlocker>)

# --- Install: copies the plugin next to the game's ASI loader ----------------------------------------
# cmake --install build --prefix "<game>/Polaris/Binaries/Win64/plugins"
install(TARGETS Tekken8FpsUnlocker RUNTIME DESTINATION .)
install(FILES Tekken8FpsUnlocker.ini DESTINATION .)
