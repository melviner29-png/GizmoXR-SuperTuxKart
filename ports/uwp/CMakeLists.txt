# SuperTuxKart UWP port scaffold.
# Build wrapper for the Xbox Dev Mode package.

cmake_minimum_required(VERSION 3.14)

set(CMAKE_SYSTEM_NAME WindowsStore CACHE STRING "Target UWP")
set(CMAKE_SYSTEM_VERSION 10.0.19041.0 CACHE STRING "Windows SDK version")

project(supertuxkart-uwp LANGUAGES C CXX)

if(CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "Supported build types" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(STK_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(STK_UWP_DEPS_ROOT "${CMAKE_CURRENT_LIST_DIR}/third_party/uwp-deps" CACHE PATH "Root of the local UWP SDL and Mesa dependency bundle")
set(STK_UWP_X64_DIR "${STK_UWP_DEPS_ROOT}/x64")
set(STK_UWP_BIN_DIR "${STK_UWP_X64_DIR}/bin")
set(STK_UWP_LIB_DIR "${STK_UWP_X64_DIR}/lib")
set(STK_UWP_INCLUDE_DIR "${STK_UWP_X64_DIR}/include")
set(STK_UWP_GLAD_DIR "${CMAKE_CURRENT_LIST_DIR}/third_party/glad-compat")
set(STK_UWP_GLAD_INCLUDE_DIR "${STK_UWP_GLAD_DIR}/include")
set(STK_UWP_GLAD_SOURCE "${STK_UWP_GLAD_DIR}/src/gl.c")
set(STK_WINDOWS_DEPS_ROOT "${STK_REPO_ROOT}/dependencies-win-x86_64" CACHE PATH "Root of the normal SuperTuxKart Windows dependency bundle")
set(STK_ASSETS_ROOT "${STK_REPO_ROOT}/../stk-assets" CACHE PATH "Root of the SuperTuxKart asset checkout")

if(NOT EXISTS "${STK_UWP_LIB_DIR}/SDL2.lib")
	message(FATAL_ERROR "SDL2.lib was not found under ${STK_UWP_LIB_DIR}. Copy the UWP dependency bundle before configuring.")
endif()

if(NOT EXISTS "${STK_UWP_GLAD_SOURCE}")
	message(FATAL_ERROR "GLAD compatibility source was not found under ${STK_UWP_GLAD_DIR}.")
endif()

if(NOT EXISTS "${STK_WINDOWS_DEPS_ROOT}/bin")
	message(FATAL_ERROR "SuperTuxKart Windows dependency DLL folder was not found under ${STK_WINDOWS_DEPS_ROOT}/bin. Follow INSTALL.md and unpack dependencies-win-x86_64 before configuring.")
endif()

foreach(required_runtime_file IN ITEMS
	"${STK_UWP_BIN_DIR}/SDL2.dll"
	"${STK_UWP_BIN_DIR}/opengl32.dll"
	"${STK_UWP_BIN_DIR}/dxil.dll"
	"${STK_UWP_BIN_DIR}/libgallium_wgl.dll"
	"${STK_UWP_BIN_DIR}/z-1.dll"
)
	if(NOT EXISTS "${required_runtime_file}")
		message(FATAL_ERROR "Required UWP runtime file was not found: ${required_runtime_file}")
	endif()
endforeach()

set(BUILD_RECORDER OFF CACHE BOOL "Build OpenGL recorder" FORCE)
set(NO_SHADERC ON CACHE BOOL "Disable Vulkan shaderc support for the first UWP build" FORCE)
set(USE_DIRECTX OFF CACHE BOOL "Do not build the desktop DirectX 9 driver for UWP" FORCE)
set(USE_WIIUSE OFF CACHE BOOL "Disable WiiUse for UWP" FORCE)
set(USE_SYSTEM_ENET OFF CACHE BOOL "Use bundled ENet for UWP" FORCE)
set(USE_SYSTEM_MCPP OFF CACHE BOOL "Use bundled mcpp for UWP" FORCE)
set(USE_SYSTEM_SQUISH OFF CACHE BOOL "Use bundled squish for UWP" FORCE)
set(CHECK_ASSETS OFF CACHE BOOL "UWP packages assets explicitly later in the port" FORCE)
set(UWP_BUILD ON CACHE BOOL "Build SuperTuxKart as a UWP app" FORCE)

add_compile_definitions(
	UWP_BUILD=1
	SDL_MAIN_HANDLED=1
	__WINRT__=1
	WINAPI_FAMILY=WINAPI_FAMILY_APP
	NOMINMAX
	_WINSOCK_DEPRECATED_NO_WARNINGS
)

include_directories(
	"${STK_UWP_INCLUDE_DIR}"
	"${STK_UWP_INCLUDE_DIR}/SDL2"
)

add_subdirectory("${STK_REPO_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/stk")

if(TARGET mcpp)
	target_compile_definitions(mcpp PRIVATE _CRT_SECURE_NO_WARNINGS)
	target_compile_options(mcpp PRIVATE /wd4146 /wd4703)
endif()

if(TARGET graphics_engine)
	target_compile_options(graphics_engine PRIVATE /wd4703)
endif()

set_property(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY VS_STARTUP_PROJECT supertuxkart)

target_sources(supertuxkart PRIVATE
	uwp/main.cpp
	uwp/stk-entry.cpp
)

set_target_properties(supertuxkart PROPERTIES
	WIN32_EXECUTABLE TRUE
)

target_link_options(supertuxkart PRIVATE
	"/ENTRY:WinMainCRTStartup"
	"/SUBSYSTEM:WINDOWS"
)

target_compile_definitions(supertuxkart PRIVATE
	UWP_BUILD=1
	SDL_MAIN_HANDLED=1
	__WINRT__=1
	WINAPI_FAMILY=WINAPI_FAMILY_APP
	NOMINMAX
	_WINSOCK_DEPRECATED_NO_WARNINGS
)

target_include_directories(supertuxkart PRIVATE
	"${STK_UWP_INCLUDE_DIR}"
	"${STK_UWP_INCLUDE_DIR}/SDL2"
)

set(PACKAGE_FILES
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Package.appxmanifest"
)

set(PACKAGE_ASSETS
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/LargeTile.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/SmallTile.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/SplashScreen.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/Square150x150Logo.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/Square44x44Logo.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/StoreLogo.png"
	"${CMAKE_CURRENT_SOURCE_DIR}/uwp/Assets/WideTile.png"
)

set_source_files_properties(${PACKAGE_FILES} TARGET_DIRECTORY supertuxkart PROPERTIES
	VS_DEPLOYMENT_CONTENT TRUE
	VS_DEPLOYMENT_LOCATION "."
)

set_source_files_properties(${PACKAGE_ASSETS} TARGET_DIRECTORY supertuxkart PROPERTIES
	VS_COPY_TO_OUT_DIR Always
	VS_DEPLOYMENT_CONTENT TRUE
	VS_DEPLOYMENT_LOCATION "Assets"
)

target_sources(supertuxkart PRIVATE
	${PACKAGE_FILES}
	${PACKAGE_ASSETS}
)

function(stk_uwp_deploy_file file_path deploy_location)
	if(NOT EXISTS "${file_path}")
		message(WARNING "Skipping missing deployment file: ${file_path}")
		return()
	endif()

	target_sources(supertuxkart PRIVATE "${file_path}")
	set_source_files_properties("${file_path}" TARGET_DIRECTORY supertuxkart PROPERTIES
		VS_COPY_TO_OUT_DIR Always
		VS_DEPLOYMENT_CONTENT TRUE
		VS_DEPLOYMENT_LOCATION "${deploy_location}"
	)
endfunction()

foreach(runtime_file IN ITEMS
	"${STK_UWP_BIN_DIR}/SDL2.dll"
	"${STK_UWP_BIN_DIR}/opengl32.dll"
	"${STK_UWP_BIN_DIR}/dxil.dll"
	"${STK_UWP_BIN_DIR}/libgallium_wgl.dll"
	"${STK_UWP_BIN_DIR}/z-1.dll"
)
	stk_uwp_deploy_file("${runtime_file}" ".")
endforeach()

stk_uwp_deploy_file("${STK_REPO_ROOT}/COPYING" "licenses")
file(GLOB STK_UWP_LICENSE_FILES "${STK_UWP_DEPS_ROOT}/licenses/*")
foreach(license_file IN LISTS STK_UWP_LICENSE_FILES)
	stk_uwp_deploy_file("${license_file}" "licenses")
endforeach()

file(GLOB STK_WINDOWS_RUNTIME_DLLS "${STK_WINDOWS_DEPS_ROOT}/bin/*.dll")
foreach(runtime_file IN LISTS STK_WINDOWS_RUNTIME_DLLS)
	get_filename_component(runtime_name "${runtime_file}" NAME)
	if(runtime_name STREQUAL "SDL2.dll")
		# UWP SDL2 is already in the package. The desktop DLL can stay out.
		continue()
	endif()
	if(runtime_name STREQUAL "libopenglrecorder.dll")
		# The recorder is off here. Its desktop runtime stays out of the package.
		continue()
	endif()
	stk_uwp_deploy_file("${runtime_file}" ".")
endforeach()

file(GLOB_RECURSE STK_CORE_DATA_FILES CONFIGURE_DEPENDS "${STK_REPO_ROOT}/data/*")
foreach(data_file IN LISTS STK_CORE_DATA_FILES)
	if(IS_DIRECTORY "${data_file}")
		continue()
	endif()
	if(data_file MATCHES "/\\.svn/")
		continue()
	endif()

	file(RELATIVE_PATH data_relative_path "${STK_REPO_ROOT}/data" "${data_file}")
	get_filename_component(data_relative_dir "${data_relative_path}" DIRECTORY)
	if(data_relative_dir STREQUAL "")
		set(data_deploy_location "data")
	else()
		set(data_deploy_location "data/${data_relative_dir}")
	endif()

	# STK still looks beside the app for data. Put the core files there.
	stk_uwp_deploy_file("${data_file}" "${data_deploy_location}")
endforeach()

if(EXISTS "${STK_ASSETS_ROOT}")
	file(GLOB_RECURSE STK_ASSET_FILES CONFIGURE_DEPENDS "${STK_ASSETS_ROOT}/*")
	foreach(asset_file IN LISTS STK_ASSET_FILES)
		if(IS_DIRECTORY "${asset_file}")
			continue()
		endif()
		if(asset_file MATCHES "/\\.svn/")
			continue()
		endif()

		file(RELATIVE_PATH asset_relative_path "${STK_ASSETS_ROOT}" "${asset_file}")
		get_filename_component(asset_relative_dir "${asset_relative_path}" DIRECTORY)
		if(asset_relative_dir STREQUAL "")
			set(asset_deploy_location "data")
		else()
			set(asset_deploy_location "data/${asset_relative_dir}")
		endif()

		# The asset checkout lives elsewhere. The package still wants one plain data folder.
		stk_uwp_deploy_file("${asset_file}" "${asset_deploy_location}")
	endforeach()
else()
	message(WARNING "stk-assets was not found at ${STK_ASSETS_ROOT}. The UWP package will include core data, but races need the official asset checkout too.")
endif()

target_link_libraries(supertuxkart
	"${STK_UWP_LIB_DIR}/SDL2.lib"
	WindowsApp.lib
)

message(STATUS "SuperTuxKart UWP scaffold configured from ${STK_REPO_ROOT}")
message(STATUS "UWP wrapper files are attached to the real SuperTuxKart target.")

# GX94: use the import libraries paired with the packaged mbedTLS DLLs.
target_link_libraries(supertuxkart
    "${STK_REPO_ROOT}/dependencies-win-x86_64/lib/libmbedtls.lib"
    "${STK_REPO_ROOT}/dependencies-win-x86_64/lib/libmbedx509.lib")

target_sources(supertuxkart PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/uwp/gizmoxr_stream.cpp")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/uwp/gizmoxr_stream.cpp" TARGET_DIRECTORY supertuxkart PROPERTIES COMPILE_OPTIONS "/ZW")
target_link_libraries(supertuxkart d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib)

target_link_options(supertuxkart PRIVATE /NODEFAULTLIB:vccorlib /NODEFAULTLIB:msvcrt vccorlib.lib msvcrt.lib)
