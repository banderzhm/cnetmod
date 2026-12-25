include_guard(GLOBAL)

# ==============================================================================
# BoringSSL Submodule Support
# ==============================================================================
set(CNETMOD_USE_BORINGSSL_SUBMODULE ON CACHE BOOL
    "Use the bundled BoringSSL submodule (required by cnetmod)" FORCE)

# BoringSSL build options
option(BORINGSSL_BUILD_SHARED "Build shared libraries instead of static" OFF)
option(BORINGSSL_ENABLE_ASM "Enable assembly optimizations" ON)
option(BORINGSSL_FIPS "Build with FIPS mode" OFF)
# Windows NASM is intentionally opt-in.  A tool merely being discoverable is
# not enough to select this path: deployments which do not validate their NASM
# toolchain must retain BoringSSL's portable C++ implementation.
option(CNETMOD_ALLOW_WINDOWS_BORINGSSL_NASM
    "Allow BoringSSL NASM assembly on Windows (requires validated toolchain)" OFF)
set(CNETMOD_BORINGSSL_PREBUILT_DIR "" CACHE PATH
    "Optional directory containing prebuilt BoringSSL ssl/crypto libraries to skip submodule rebuild")

macro(cnetmod_configure_boringssl_submodule)
    if(CNETMOD_ENABLE_SSL AND CNETMOD_USE_BORINGSSL_SUBMODULE)
        set(CNETMOD_BORINGSSL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/boringssl")

        set(_cnetmod_used_prebuilt_boringssl FALSE)
        if(CNETMOD_BORINGSSL_PREBUILT_DIR)
            find_library(_cnetmod_prebuilt_bssl_ssl NAMES ssl libssl
                PATHS "${CNETMOD_BORINGSSL_PREBUILT_DIR}" "${CNETMOD_BORINGSSL_PREBUILT_DIR}/lib"
                NO_DEFAULT_PATH)
            find_library(_cnetmod_prebuilt_bssl_crypto NAMES crypto libcrypto
                PATHS "${CNETMOD_BORINGSSL_PREBUILT_DIR}" "${CNETMOD_BORINGSSL_PREBUILT_DIR}/lib"
                NO_DEFAULT_PATH)
            if(_cnetmod_prebuilt_bssl_ssl AND _cnetmod_prebuilt_bssl_crypto AND EXISTS "${CNETMOD_BORINGSSL_DIR}/include/openssl/ssl.h")
                message(STATUS "Using prebuilt BoringSSL from: ${CNETMOD_BORINGSSL_PREBUILT_DIR}")
                if(NOT TARGET crypto)
                    add_library(crypto STATIC IMPORTED GLOBAL)
                    set_target_properties(crypto PROPERTIES
                        IMPORTED_LOCATION "${_cnetmod_prebuilt_bssl_crypto}"
                        INTERFACE_INCLUDE_DIRECTORIES "${CNETMOD_BORINGSSL_DIR}/include")
                endif()
                if(NOT TARGET ssl)
                    add_library(ssl STATIC IMPORTED GLOBAL)
                    set_target_properties(ssl PROPERTIES
                        IMPORTED_LOCATION "${_cnetmod_prebuilt_bssl_ssl}"
                        INTERFACE_INCLUDE_DIRECTORIES "${CNETMOD_BORINGSSL_DIR}/include"
                        INTERFACE_LINK_LIBRARIES crypto)
                endif()
                set(BoringSSL_FOUND TRUE)
                set(BoringSSL_INCLUDE_DIRS "${CNETMOD_BORINGSSL_DIR}/include")
                set(BoringSSL_LIBRARIES ssl crypto)
                set(CNETMOD_HAS_SSL ON)
                if(CNETMOD_ENABLE_BORINGSSL_QUIC)
                    set(CNETMOD_HAS_QUIC ON)
                endif()
                set(_cnetmod_used_prebuilt_boringssl TRUE)
            endif()
        endif()

        if(NOT _cnetmod_used_prebuilt_boringssl AND EXISTS "${CNETMOD_BORINGSSL_DIR}/CMakeLists.txt")
            message(STATUS "Using BoringSSL from submodule: ${CNETMOD_BORINGSSL_DIR}")

            # Configure BoringSSL build options
            if(BORINGSSL_BUILD_SHARED)
                set(BUILD_SHARED_LIBS ON CACHE BOOL "" FORCE)
                message(STATUS "BoringSSL: Building shared libraries")
            else()
                set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
                message(STATUS "BoringSSL: Building static libraries")
            endif()

            # BoringSSL requires NASM for optimized x86/x64 Windows builds.
            # A standard Visual Studio Build Tools installation does not ship it,
            # so make the portable C++ implementation the automatic fallback.
            set(_cnetmod_boringssl_disable_asm OFF)
            if(WIN32 AND NOT CNETMOD_ALLOW_WINDOWS_BORINGSSL_NASM)
                set(_cnetmod_boringssl_disable_asm ON)
                message(STATUS "BoringSSL: Windows NASM path disabled; using portable C++ implementation")
            endif()
            if(NOT BORINGSSL_ENABLE_ASM)
                set(_cnetmod_boringssl_disable_asm ON)
            endif()
            if(WIN32 AND BORINGSSL_ENABLE_ASM AND CNETMOD_ALLOW_WINDOWS_BORINGSSL_NASM)
                find_program(_cnetmod_boringssl_nasm NAMES nasm nasm.exe)
                if(NOT _cnetmod_boringssl_nasm)
                    set(_cnetmod_boringssl_disable_asm ON)
                    message(STATUS "BoringSSL: NASM not found; using portable C++ implementation")
                endif()
            endif()

            if(_cnetmod_boringssl_disable_asm)
                set(FORCE_DO_ASM OFF CACHE BOOL "" FORCE)
                set(NO_ASM ON CACHE BOOL "" FORCE)
                # This is the BoringSSL option that controls enable_language(ASM_NASM).
                set(OPENSSL_NO_ASM "1")
                message(STATUS "BoringSSL: Assembly optimizations disabled")
            else()
                message(STATUS "BoringSSL: Assembly optimizations enabled")
            endif()

            if(BORINGSSL_FIPS)
                set(BORINGSSL_ENABLE_FIPS ON CACHE BOOL "" FORCE)
                message(STATUS "BoringSSL: FIPS mode enabled")
            endif()

            # Build BoringSSL. The root project deliberately uses broad MSVC
            # compile options for C++ modules (/std:c++latest, /utf-8, etc.).
            # CMake propagates directory compile options to subdirectories;
            # if they reach BoringSSL, the Visual Studio generator also passes
            # them to NASM. NASM then rejects the MSVC-only switches and the
            # build fails with MSB3721 on GitHub's Windows runner.
            #
            # Keep those options isolated on MSVC, then restore cnetmod's
            # options for all subsequent project targets. On Unix, BoringSSL
            # must inherit the selected libc++ include/runtime flags so that
            # its static archives use the same C++ ABI as cnetmod.
            # Skip BoringSSL's internal tests, fuzzers, libunwind probes, and
            # Google Benchmark subproject during cnetmod configuration.
            # Force the CACHE variable so BoringSSL's `include(CTest)` cannot
            # observe a stale BUILD_TESTING=ON cache entry.
            set(_cnetmod_saved_build_testing_defined FALSE)
            if(DEFINED CACHE{BUILD_TESTING})
                set(_cnetmod_saved_build_testing_defined TRUE)
                set(_cnetmod_saved_build_testing "$CACHE{BUILD_TESTING}")
            elseif(DEFINED BUILD_TESTING)
                set(_cnetmod_saved_build_testing_defined TRUE)
                set(_cnetmod_saved_build_testing "${BUILD_TESTING}")
            endif()
            set(BUILD_TESTING OFF CACHE BOOL "Disable BoringSSL internal tests" FORCE)
            if(MSVC)
                get_directory_property(_cnetmod_saved_compile_options COMPILE_OPTIONS)
                set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "")
                add_subdirectory("${CNETMOD_BORINGSSL_DIR}" third_party/boringssl/build EXCLUDE_FROM_ALL)
                set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "${_cnetmod_saved_compile_options}")
            else()
                add_subdirectory("${CNETMOD_BORINGSSL_DIR}" third_party/boringssl/build EXCLUDE_FROM_ALL)
            endif()
            if(_cnetmod_saved_build_testing_defined)
                set(BUILD_TESTING "${_cnetmod_saved_build_testing}" CACHE BOOL "Build the testing tree." FORCE)
            else()
                unset(BUILD_TESTING CACHE)
            endif()

            # cnetmod enables broad warnings globally.  BoringSSL deliberately
            # keeps compatibility no-op parameters, so do not promote its
            # third-party warnings to build failures.
            if(TARGET fipsmodule)
                cnetmod_configure_third_party_cxx_target(fipsmodule)
                if(NOT MSVC)
                    target_compile_options(fipsmodule PRIVATE -Wno-error)
                endif()
            endif()
            foreach(_boringssl_target IN ITEMS crypto ssl)
                if(TARGET ${_boringssl_target})
                    cnetmod_configure_third_party_cxx_target(${_boringssl_target})
                    if(NOT MSVC)
                        target_compile_options(${_boringssl_target} PRIVATE
                            -Wno-error
                            -Wno-unused-parameter)
                    endif()
                endif()
            endforeach()

            # Find the targets directly - BoringSSL exports 'crypto' and 'ssl' targets
            if(TARGET crypto AND TARGET ssl)
                set(BoringSSL_FOUND TRUE)
                set(CNETMOD_HAS_SSL ON)
                set(BoringSSL_INCLUDE_DIRS "${CNETMOD_BORINGSSL_DIR}/include")
                set(BoringSSL_LIBRARIES ssl crypto)

                message(STATUS "BoringSSL submodule targets found: ssl, crypto")
            else()
                message(WARNING "BoringSSL submodule built but targets not found. Checking for library files...")
                # Fallback: look for static libraries
                if(MSVC)
                    # Visual Studio builds output to out/Release
                    if(EXISTS "${CNETMOD_BORINGSSL_DIR}/out/Release/ssl.lib" AND EXISTS "${CNETMOD_BORINGSSL_DIR}/out/Release/crypto.lib")
                        add_library(BoringSSL::ssl STATIC IMPORTED)
                        set_target_properties(BoringSSL::ssl PROPERTIES
                            IMPORTED_LOCATION "${CNETMOD_BORINGSSL_DIR}/out/Release/ssl.lib"
                        )

                        add_library(BoringSSL::crypto STATIC IMPORTED)
                        set_target_properties(BoringSSL::crypto PROPERTIES
                            IMPORTED_LOCATION "${CNETMOD_BORINGSSL_DIR}/out/Release/crypto.lib"
                        )

                        set(BoringSSL_FOUND TRUE)
                        set(BoringSSL_INCLUDE_DIRS "${CNETMOD_BORINGSSL_DIR}/include")
                        set(BoringSSL_LIBRARIES BoringSSL::ssl BoringSSL::crypto)
                    endif()
                elseif(UNIX OR APPLE)
                    # Unix-like systems build to src/out or lib
                    set(_potential_lib_dirs "" "${CNETMOD_BORINGSSL_DIR}/src/out/Debug")
                    set(_potential_lib_dirs "${_potential_lib_dirs}" "${CNETMOD_BORINGSSL_DIR}/src/out/Release")
                    set(_potential_lib_dirs "${_potential_lib_dirs}" "${CNETMOD_BORINGSSL_DIR}/lib")

                    foreach(lib_dir ${_potential_lib_dirs})
                        if(EXISTS "${lib_dir}/libssl.a" AND EXISTS "${lib_dir}/libcrypto.a")
                            add_library(BoringSSL::ssl STATIC IMPORTED)
                            set_target_properties(BoringSSL::ssl PROPERTIES
                                IMPORTED_LOCATION "${lib_dir}/libssl.a"
                            )

                            add_library(BoringSSL::crypto STATIC IMPORTED)
                            set_target_properties(BoringSSL::crypto PROPERTIES
                                IMPORTED_LOCATION "${lib_dir}/libcrypto.a"
                            )

                            set(BoringSSL_FOUND TRUE)
                            set(BoringSSL_INCLUDE_DIRS "${CNETMOD_BORINGSSL_DIR}/include")
                            set(BoringSSL_LIBRARIES BoringSSL::ssl BoringSSL::crypto)
                            break()
                        endif()
                    endforeach()
                endif()
            endif()
        elseif(NOT _cnetmod_used_prebuilt_boringssl)
            message(FATAL_ERROR "cnetmod requires the initialized BoringSSL submodule at ${CNETMOD_BORINGSSL_DIR}")
        endif()
    endif()
endmacro()

macro(cnetmod_configure_boringssl_quic)
    # First check submodule
    cnetmod_configure_boringssl_submodule()

    option(CNETMOD_ENABLE_BORINGSSL_QUIC "Use BoringSSL with QUIC API support" OFF)
    set(CNETMOD_HAS_QUIC OFF)

    if(CNETMOD_ENABLE_SSL AND CNETMOD_ENABLE_BORINGSSL_QUIC)
        if(BoringSSL_FOUND)
            set(CNETMOD_HAS_QUIC ON)
            # CNETMOD_HAS_SSL describes availability of the SSL abstraction,
            # not a particular provider.  BoringSSL is the sole provider when
            # QUIC is enabled.
            set(CNETMOD_HAS_SSL ON)
            message(STATUS "BoringSSL with QUIC API found - QUIC support enabled")

            # Include directories and linking are wired after the target
            # exists, in cnetmod_link_third_party_dependencies().
        else()
            message(WARNING "BoringSSL not found - QUIC support disabled even if requested. "
                          "Please install BoringSSL via vcpkg or use BoringSSL submodule.")
            set(CNETMOD_HAS_QUIC FALSE)
        endif()
    elseif(CNETMOD_ENABLE_SSL AND NOT CNETMOD_ENABLE_BORINGSSL_QUIC)
        # The bundled provider is available for TLS; its QUIC API is opt-in.
        message(STATUS "BoringSSL TLS enabled - QUIC support not requested")
        set(CNETMOD_HAS_QUIC FALSE)
    else()
        set(CNETMOD_HAS_QUIC FALSE)
    endif()
endmacro()
