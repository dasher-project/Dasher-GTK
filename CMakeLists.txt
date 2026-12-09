cmake_minimum_required(VERSION 3.20)
project(DasherGTK)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Dasher)

###############################
# Building Dasher CAPI Library
###############################

set(BUILD_CAPI ON CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("DasherCore")

###############################
# Using/Building GTK
###############################

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK REQUIRED gtk4)
pkg_check_modules(GTKMM REQUIRED gtkmm-4.0)

# atspi (RFC 0015 clause 8 / RFC 0019 clause 6): the direct-mode target
# context watcher listens to focus + caret-moved events and reads target
# text via the AtspiText interface. Optional at build time; the watcher
# degrades to unavailable when the lib or the session bus is missing.
pkg_check_modules(ATSPI atspi-2)

# libcurl backs the analytics HTTP transport (POST to PostHog). Optional: it is
# present in the GNOME/freedesktop SDK (Flatpak) and Linux CI, but not every
# toolchain ships it (e.g. GVSBuild on Windows). When absent the app still
# builds and events are queued but not transmitted (see HAS_ANALYTICS_CURL).
find_package(CURL)
# bzip2: decompressing the sherpa-onnx model archives (.tar.bz2) in
# the model downloader (Linux only; harmless elsewhere).
find_package(BZip2)

###############################
# Using/Building SDL3
###############################

set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)

set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
set(SDL_VIDEO OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_JOYSTICK ON CACHE BOOL "" FORCE)
set(SDL_HAPTIC ON CACHE BOOL "" FORCE)
set(SDL_HIDAPI ON CACHE BOOL "" FORCE)
set(SDL_POWER OFF CACHE BOOL "" FORCE)
set(SDL_SENSOR OFF CACHE BOOL "" FORCE)
set(SDL_DIALOG OFF CACHE BOOL "" FORCE)

IF(${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
	set(SDL_VIDEO ON CACHE BOOL "" FORCE)
ENDIF()

add_subdirectory("Thirdparty/SDL" EXCLUDE_FROM_ALL)

###############################
# rust-tts-wrapper
###############################

set(TTS_WRAPPER_DIR "${CMAKE_CURRENT_LIST_DIR}/rust-tts-wrapper")
set(TTS_WRAPPER_BUILD_DIR "${CMAKE_BINARY_DIR}/rust-tts-wrapper")
set(TTS_WRAPPER_VERSION "1.17.0" CACHE STRING "rust-tts-wrapper version to download")

if(EXISTS "${TTS_WRAPPER_DIR}/Cargo.toml")
	# cargo names the staticlib per target: MSVC produces rust_tts_wrapper.lib,
	# GNU/Unix toolchains produce librust_tts_wrapper.a.
	if(WIN32)
		set(TTS_WRAPPER_LIB "${TTS_WRAPPER_BUILD_DIR}/release/rust_tts_wrapper.lib")
	else()
		set(TTS_WRAPPER_LIB "${TTS_WRAPPER_BUILD_DIR}/release/librust_tts_wrapper.a")
	endif()
	set(TTS_WRAPPER_HEADER "${TTS_WRAPPER_DIR}/include/tts_wrapper.h")

	if(APPLE)
		set(TTS_WRAPPER_FEATURES_DEFAULT "avsynth,cloud")
	elseif(WIN32)
		set(TTS_WRAPPER_FEATURES_DEFAULT "sapi,cloud")
	else()
		# sherpaonnx: offline neural TTS via the embedded AACTools model
		# registry. Linux links the k2-fsa static tarball (sherpa +
		# onnxruntime baked in); the macOS/Windows GTK builds stay
		# cloud+system until their prebuilt archives are validated.
		# sherpa-g2p: voicegarden lexicon bundles for non-English
		# voices (the no-espeak phonemization path) — fetched at
		# runtime, the build stays offline.
		# speaker: in-process cpal playback on Linux (#139) — warm ALSA
		# stream, stop() interrupts within one buffer, no subprocess,
		# no spoken audio on disk. Needs libasound2-dev at build time.
		set(TTS_WRAPPER_FEATURES_DEFAULT "system,cloud,sherpaonnx,sherpa-g2p,speaker,display_names")
	endif()
	if(NOT TTS_WRAPPER_FEATURES)
		set(TTS_WRAPPER_FEATURES "${TTS_WRAPPER_FEATURES_DEFAULT}")
	endif()

	if(EXISTS "${TTS_WRAPPER_LIB}")
		add_custom_target(tts_wrapper DEPENDS "${TTS_WRAPPER_LIB}")
	else()
		add_custom_command(
			OUTPUT "${TTS_WRAPPER_LIB}"
			COMMAND cargo build --release --no-default-features --features ${TTS_WRAPPER_FEATURES} --target-dir "${TTS_WRAPPER_BUILD_DIR}"
			WORKING_DIRECTORY "${TTS_WRAPPER_DIR}"
			DEPENDS "${TTS_WRAPPER_DIR}/src/lib.rs"
			COMMENT "Building rust-tts-wrapper static library (features: ${TTS_WRAPPER_FEATURES})"
		)
		add_custom_target(tts_wrapper DEPENDS "${TTS_WRAPPER_LIB}")
	endif()
endif()

###############################
# Building Dasher-UI
###############################

file(GLOB_RECURSE HEADER_FILES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_LIST_DIR}/src/*.h
    ${CMAKE_CURRENT_LIST_DIR}/src/**/*.h
)
file(GLOB_RECURSE SOURCE_FILES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_LIST_DIR}/src/*.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/**/*.cpp
)

###############################
# Embedded resources (GResource)
###############################

# Compile UIStyle.css into the binary as a GResource so the stylesheet loads
# regardless of the current working directory or install layout. Flatpak and
# AppImage place the css in different locations relative to the executable, so
# any file-path lookup was fragile; embedding removes the dependency entirely.
find_program(GLIB_COMPILE_RESOURCES NAMES glib-compile-resources REQUIRED)

# X11 (optional): keyboard mode uses it to make the window refuse keyboard
# focus and stay on top while typing into other apps (v5 parity, RFC 0015).
# Wayland has no equivalent for regular apps — there the mode works, but the
# user must steer without clicking the canvas.
find_package(X11)

# ── i18n (RFC 0003): gettext for the UI chrome ────────────────────────────
# Compiles po/*.po → po/*.mo at build time. The .mo files land in the build
# tree's locale layout so running from the build dir finds them via the "."
# fallback bindtextdomain() in main.cpp; the install rule puts them under
# <prefix>/share/locale for packaged builds.
find_program(XGETTEXT_EXECUTABLE xgettext)
find_program(MSGFMT_EXECUTABLE msgfmt)
set(GETTEXT_PACKAGE "dasher-gtk")
# Not a plain set(... CACHE): pugixml and SDL include GNUInstallDirs too, which
# leaves CMAKE_INSTALL_LOCALEDIR in the cache as an empty string.
include(GNUInstallDirs)
if(MSGFMT_EXECUTABLE)
	file(GLOB PO_FILES ${CMAKE_CURRENT_LIST_DIR}/po/*.po)
	set(MO_FILES)
	foreach(PO ${PO_FILES})
		get_filename_component(Locale ${PO} NAME_WE)
		# The catalogue says zh-CN, gettext looks for zh_CN.
		string(REPLACE "-" "_" Locale ${Locale})
		set(MO ${CMAKE_CURRENT_BINARY_DIR}/po/${Locale}/LC_MESSAGES/${GETTEXT_PACKAGE}.mo)
		add_custom_command(OUTPUT ${MO}
			COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/po/${Locale}/LC_MESSAGES
			COMMAND ${MSGFMT_EXECUTABLE} -o ${MO} ${PO}
			DEPENDS ${PO}
			COMMENT "Compiling ${Locale} translation"
			VERBATIM)
		list(APPEND MO_FILES ${MO})
		# The locale subdirectory must be part of the install path: gettext
		# searches <dir>/<locale>/LC_MESSAGES/<domain>.mo, so the .mo for
		# French must land at share/locale/fr/LC_MESSAGES/dasher-gtk.mo.
		install(FILES ${MO}
			DESTINATION ${CMAKE_INSTALL_LOCALEDIR}/${Locale}/LC_MESSAGES)
	endforeach()
	add_custom_target(translations ALL DEPENDS ${MO_FILES})
else()
	message(STATUS "gettext msgfmt not found — UI chrome will be English only")
endif()
if(X11_FOUND)
    set(DASHER_X11_LIBS X11::X11)
    set(DASHER_X11_DEFS -DDASHER_HAVE_X11)
else()
    set(DASHER_X11_LIBS "")
    set(DASHER_X11_DEFS "")
endif()
set(GRESOURCE_XML ${CMAKE_CURRENT_LIST_DIR}/src/dasher.gresource.xml)
set(GRESOURCE_C ${CMAKE_BINARY_DIR}/dasher_resources.c)
file(GLOB LUCIDE_ICONS ${CMAKE_CURRENT_LIST_DIR}/src/icons/*.svg)
add_custom_command(
    OUTPUT ${GRESOURCE_C}
    COMMAND ${GLIB_COMPILE_RESOURCES}
            --target=${GRESOURCE_C}
            --sourcedir=${CMAKE_CURRENT_LIST_DIR}/src
            --generate-source
            ${GRESOURCE_XML}
    DEPENDS ${GRESOURCE_XML} ${CMAKE_CURRENT_LIST_DIR}/src/UIStyle.css ${LUCIDE_ICONS}
    COMMENT "Compiling GResource bundle (UIStyle.css + Lucide icons)"
    VERBATIM
)
# A custom command's OUTPUT rule is only visible in the directory that
# declares it, so targets in tests/ listing ${GRESOURCE_C} as a source can't
# regenerate it on a clean tree. This named target carries the dependency
# across directories (per @owenpkent's review of #44).
add_custom_target(dasher_gresource DEPENDS ${GRESOURCE_C})

ADD_Executable(Dasher
	${HEADER_FILES}
	${SOURCE_FILES}
	${GRESOURCE_C}
)

# Version string surfaced to analytics/crash reports as app_version, and in
# Preferences -> Privacy (RFC 0016). Derived from the most recent v* tag via
# `git describe` so a tagged build always reports its tag and dev builds
# report something like "0.2.2-5-g1a2b3c4" — no manual bumping, no drift
# between the tag and what the app claims (it read a hardcoded "0.2.2" for
# several releases). The CACHE default is the fallback for tarball builds
# where no git metadata exists; keep it in sync with the latest tag. Also
# keep packaging/org.alternativeinterface.dasher.metainfo.xml releases in
# sync — validate-metadata.yml checks they agree on tag builds.
find_program(GIT_EXECUTABLE git)
if(GIT_EXECUTABLE)
	execute_process(
		COMMAND ${GIT_EXECUTABLE} describe --tags --match "v*" --dirty
		WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
		OUTPUT_VARIABLE GIT_DESCRIBE
		OUTPUT_STRIP_TRAILING_WHITESPACE
		ERROR_QUIET
		RESULT_VARIABLE GIT_DESCRIBE_RESULT
	)
endif()
set(DASHER_GTK_FALLBACK_VERSION "6.0.3" CACHE STRING "Dasher-GTK version when git metadata is absent (tarball builds)")
if(GIT_DESCRIBE_RESULT EQUAL 0 AND GIT_DESCRIBE MATCHES "^v[0-9]")
	string(REGEX REPLACE "^v" "" DASHER_GTK_VERSION "${GIT_DESCRIBE}")
else()
	set(DASHER_GTK_VERSION "${DASHER_GTK_FALLBACK_VERSION}")
endif()
message(STATUS "Dasher-GTK version: ${DASHER_GTK_VERSION}")
target_compile_definitions(Dasher PRIVATE DASHER_GTK_VERSION="${DASHER_GTK_VERSION}")
# RFC 0022 item 3: CAPI compatibility gate. The frontend declares the
# minimum DasherCore C-API level it requires; the build FAILS if the pinned
# engine's dasher.h is older — "can I bump the engine?" becomes a check
# instead of changelog archaeology.
set(REQUIRED_DASHER_CAPI_VERSION 3)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/DasherCore/src/dasher.h" _dasher_h)
string(REGEX MATCH "#define[ \t]+DASHER_CAPI_VERSION[ \t]+([0-9]+)" _m "${_dasher_h}")
if(NOT CMAKE_MATCH_1)
	message(FATAL_ERROR "CAPI gate: DASHER_CAPI_VERSION not found in the pinned dasher.h (submodule not checked out?)")
endif()
if(CMAKE_MATCH_1 LESS REQUIRED_DASHER_CAPI_VERSION)
	message(FATAL_ERROR "CAPI gate: pinned DasherCore exposes CAPI version ${CMAKE_MATCH_1}, this frontend requires >= ${REQUIRED_DASHER_CAPI_VERSION}. Bump the DasherCore submodule (see .github/workflows/shared-deps-bump.yml).")
endif()
message(STATUS "CAPI gate: pinned DasherCore CAPI version ${CMAKE_MATCH_1} (required >= ${REQUIRED_DASHER_CAPI_VERSION}) — OK")

# RFC 0022 item 4: the bundled DasherCore's version (git describe of the
# submodule pin) — the engine is built from this tree, so the pin IS what
# runs. Exact describe string (pin commits past a tag matter for triage).
set(DASHER_CORE_FALLBACK_VERSION "unknown" CACHE STRING "DasherCore version when the submodule has no git metadata")
set(DASHER_CORE_VERSION "${DASHER_CORE_FALLBACK_VERSION}")
if(GIT_EXECUTABLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/DasherCore/.git")
	execute_process(
		COMMAND ${GIT_EXECUTABLE} describe --tags
		WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/DasherCore
		OUTPUT_VARIABLE DASHER_CORE_DESCRIBE
		OUTPUT_STRIP_TRAILING_WHITESPACE
		ERROR_QUIET
		RESULT_VARIABLE DASHER_CORE_DESCRIBE_RESULT
	)
	if(DASHER_CORE_DESCRIBE_RESULT EQUAL 0 AND DASHER_CORE_DESCRIBE MATCHES "^v[0-9]")
		set(DASHER_CORE_VERSION "${DASHER_CORE_DESCRIBE}")
	endif()
endif()
message(STATUS "DasherCore engine version: ${DASHER_CORE_VERSION}")
# Directory-scoped, not target PRIVATE: the unit tests compile
# AnalyticsClient.cpp too and would otherwise miss the define
# (selftest build caught exactly that).
add_compile_definitions(DASHER_ENGINE_VERSION="${DASHER_CORE_VERSION}")
if(MSGFMT_EXECUTABLE)
	target_compile_definitions(Dasher PRIVATE ENABLE_NLS GETTEXT_PACKAGE="${GETTEXT_PACKAGE}" LOCALEDIR="${CMAKE_INSTALL_FULL_LOCALEDIR}")
	add_dependencies(Dasher translations)
endif()

# Install as lowercase 'dasher' on Linux for desktop integration
if(UNIX AND NOT APPLE)
	# Lowercase binary, and resolve the co-located libdasher.so via $ORIGIN.
	# The app deploys as a portable directory (binary + libdasher.so together),
	# so without an $ORIGIN rpath the runtime can't find libdasher.so.
	set_target_properties(Dasher PROPERTIES
		OUTPUT_NAME "dasher"
		BUILD_WITH_INSTALL_RPATH TRUE
		INSTALL_RPATH "$ORIGIN")
endif()

if(WIN32)
	set_target_properties(Dasher PROPERTIES
		LINK_FLAGS /SUBSYSTEM:WINDOWS
	)
endif()

# #114 (crash frames): glibc's backtrace_symbols() resolves function names
# through the DYNAMIC symbol table, so without exporting the executable's
# symbols nearly every frame degrades to "binary(+0xoff)" and crash reports
# carry no function names again. macOS's backtrace_symbols() reads the symbol
# table directly, and MSVC has no execinfo path at all, so export-dynamic is
# ELF/Linux-only.
if(UNIX AND NOT APPLE)
	target_link_options(Dasher PRIVATE "-Wl,--export-dynamic")
endif()

add_dependencies(Dasher dasher)
if(TARGET tts_wrapper)
	add_dependencies(Dasher tts_wrapper)
	target_compile_definitions(Dasher PRIVATE HAS_TTS)
endif()
target_link_libraries(Dasher PRIVATE dasher SDL3::SDL3 ${GTK_LIBRARIES} ${GTKMM_LIBRARIES} ${DASHER_X11_LIBS})

# TargetContextWatcher plumbing (atspi) — X11 builds only (X11_FOUND,
# not the nonexistent DASHER_X11 variable — that miss compiled the watcher
# as its empty stub: available() always false, no watching ever).
if(ATSPI_FOUND AND X11_FOUND)
    target_include_directories(Dasher SYSTEM PRIVATE ${ATSPI_INCLUDE_DIRS})
    target_link_libraries(Dasher PRIVATE ${ATSPI_LIBRARIES})
    target_compile_definitions(Dasher PRIVATE DASHER_HAVE_ATSPI=1)
endif()
target_compile_definitions(Dasher PRIVATE ${DASHER_X11_DEFS})
if(CURL_FOUND)
	target_link_libraries(Dasher PRIVATE CURL::libcurl)
	target_compile_definitions(Dasher PRIVATE HAS_ANALYTICS_CURL)
endif()
if(TARGET tts_wrapper)
	target_include_directories(Dasher PRIVATE "${TTS_WRAPPER_DIR}/include")
	if(UNIX AND NOT APPLE)
		# Link the cdylib rather than the staticlib: cargo bundles the
		# Rust std and every native dependency (rustls, speechd,
		# sherpa-onnx + onnxruntime when the feature is on) inside it,
		# so the C++ side never has to mirror `rustc --print
		# native-static-libs` — which grew from 3 libs to the 11-archive
		# sherpa-onnx set living in a cargo-internal hash directory.
		# Resolved at runtime via the $ORIGIN rpath and the POST_BUILD
		# copy that places it next to the executable.
		target_link_libraries(Dasher PRIVATE
			"${TTS_WRAPPER_BUILD_DIR}/release/librust_tts_wrapper.so")
		# The Sherpa model browser/downloader (src/Speech): needs curl
		# for the verified downloads and bzip2 for the .tar.bz2
		# archives. Without either it compiles out and the Speech page
		# falls back to hand-typed model ids.
		if(CURL_FOUND AND BZIP2_FOUND)
			target_compile_definitions(Dasher PRIVATE HAS_TTS_DOWNLOAD)
			target_link_libraries(Dasher PRIVATE BZip2::BZip2)
		endif()
	else()
		target_link_libraries(Dasher PRIVATE "${TTS_WRAPPER_LIB}")
		if(APPLE)
			target_link_libraries(Dasher PRIVATE "-framework AVFAudio" "-framework Foundation" "-lobjc")
		elseif(WIN32)
			# The rust-tts-wrapper staticlib pulls in Rust std, getrandom and rustls,
			# whose native dependencies are not propagated when the archive is linked
			# by MSVC instead of by cargo. Mirror `rustc --print native-static-libs`.
			target_link_libraries(Dasher PRIVATE
				ntdll userenv bcrypt ws2_32 advapi32 crypt32 secur32 ncrypt ole32 oleaut32)
		endif()
	endif()
endif()
target_include_directories(Dasher SYSTEM PRIVATE ${GTK_INCLUDE_DIRS} ${GTKMM_INCLUDE_DIRS})
target_include_directories(Dasher PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src/)
target_include_directories(Dasher PRIVATE ${CMAKE_CURRENT_LIST_DIR}/DasherCore/src/)
target_include_directories(Dasher PRIVATE ${CMAKE_CURRENT_LIST_DIR}/Thirdparty/SDL/include/)
target_link_directories(Dasher PRIVATE ${GTK_LIBRARY_DIRS} ${GTKMM_LIBRARY_DIRS})

###############################
# Setting up runtime environment
###############################

# Data files are copied as a POST_BUILD step so they stay fresh on every build
# rather than only on cmake reconfigure.
set(DATA_DIR ${CMAKE_SOURCE_DIR}/DasherCore/Data)

# Absolute build-tree data path for RenderingCanvas::resolve_data_dir (issue
# #83): dev binaries find Data/ regardless of the working directory they are
# launched from. Installed copies fall back to <exe_dir>/Data (the portable
# install layout puts the binary and Data/ side by side).
target_compile_definitions(Dasher PRIVATE DASHER_GTK_BUILD_DATA_DIR="${CMAKE_BINARY_DIR}/Dasher/Data")

add_custom_command(TARGET Dasher POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/Dasher/Data
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${DATA_DIR}/alphabets ${CMAKE_BINARY_DIR}/Dasher/Data
    # DasherCore #82 ended the colors/colours split — one colours/ set now.
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${DATA_DIR}/colours ${CMAKE_BINARY_DIR}/Dasher/Data
    # RFC 0021 / #109: the control palette (Select/Move/Delete groups).
    # Without it the engine builds an EMPTY control box — one anonymous grey
    # node with no children and no labels — which is exactly what shipped.
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${DATA_DIR}/control ${CMAKE_BINARY_DIR}/Dasher/Data/control
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${DATA_DIR}/training ${CMAKE_BINARY_DIR}/Dasher/Data
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/Dasher/Strings
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/DasherCore/Strings ${CMAKE_BINARY_DIR}/Dasher/Strings
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/Dasher/Resources/License
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/Resources ${CMAKE_BINARY_DIR}/Dasher/Resources
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/Thirdparty/SDL/LICENSE.txt ${CMAKE_BINARY_DIR}/Dasher/Resources/License/LICENSE_SDL.txt
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/DasherCore/Thirdparty/pugixml/LICENSE.md ${CMAKE_BINARY_DIR}/Dasher/Resources/License/LICENSE_PugiXML.txt
    COMMENT "Copying runtime data files"
)

# Copy the shared library next to the executable
add_custom_command(TARGET Dasher POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:dasher>
        ${CMAKE_BINARY_DIR}/Dasher/
)

if(APPLE)
	set(TTS_WRAPPER_LIB_EXT "dylib")
else()
	set(TTS_WRAPPER_LIB_EXT "so")
endif()

# Copy the TTS cdylib next to the executable (Linux links it; the $ORIGIN
# rpath resolves it both from the build tree and the portable install).
# Unconditional when tts_wrapper exists: POST_BUILD ordering guarantees the
# cargo build already produced it, whereas a configure-time EXISTS test
# would skip the rule on the very first build of a fresh checkout.
if(TARGET tts_wrapper AND UNIX AND NOT APPLE)
	add_custom_command(TARGET Dasher POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"${TTS_WRAPPER_BUILD_DIR}/release/librust_tts_wrapper.so"
			${CMAKE_BINARY_DIR}/Dasher/
	)
endif()

###############################
# Setting up deployment
###############################

# USE_SOURCE_PERMISSIONS keeps the executable bit on the binary; without it
# install(DIRECTORY) forces 644 and /app/dasher becomes non-executable.
install(DIRECTORY ${CMAKE_BINARY_DIR}/Dasher/ DESTINATION . USE_SOURCE_PERMISSIONS)

###############################
# Linux desktop integration
###############################

# Additive freedesktop metadata so the app shows up in menus / software centres
# and can be packaged (Flatpak, distro packages). Does not alter the portable
# install(DIRECTORY) above; uses standard share/ locations via GNUInstallDirs.
if(UNIX AND NOT APPLE)
	include(GNUInstallDirs)
	set(DASHER_APP_ID "org.alternativeinterface.dasher")
	install(FILES packaging/${DASHER_APP_ID}.desktop
		DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
		COMPONENT dasher-metadata)
	install(FILES packaging/${DASHER_APP_ID}.metainfo.xml
		DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo
		COMPONENT dasher-metadata)
	install(FILES Resources/icon.png
		DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/48x48/apps
		RENAME ${DASHER_APP_ID}.png
		COMPONENT dasher-metadata)
endif()

###############################
# Tests
###############################

option(BUILD_GTK_TESTS "Build Dasher-GTK unit tests" ON)
if(BUILD_GTK_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif()
