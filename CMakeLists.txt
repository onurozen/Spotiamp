cmake_minimum_required(VERSION 3.5)
project(spotiamp)

option(SPOTIAMP_DEBUG_LOG "Write tiny_spotify and audio diagnostics to spotiamp_debug.log" ON)
option(USE_WEB_API "Use Spotify Web API + OAuth 2.0 PKCE backend instead of legacy tiny_spotify.obj" ON)

set(SPOTIAMP_SRCS
	com_ptr.h
	commands.h
	dialogs.h
	dialogs_win32.cpp
	resource.h
	spotifyamp.cpp
	spotifyamp.h
	spotifyamp.rc
	stdafx.h
	targetver.h
	window.cpp
	window.h
	window_sdl.cpp
	window_sdl.h
	window_win32.cpp
	window_win32.h
	vis.cpp
	visplugin.cpp
	visplugin.h
	zipfile.cpp
	zipfile.h
	audio_win32.c
	audio_eq.c
	audio_eq.h
	fpu_util.h
	tinfl.c
	tinfl.h
	shoutcast.h
	mp3.h
	build_config.h
	config.h
	types.h
	util.h
	appkey.h
	tiny_spotify/tiny_spotify.h
	app.manifest)

if(USE_WEB_API)
	list(APPEND SPOTIAMP_SRCS
		spotify_web/json_min.h
		spotify_web/spotify_auth.h
		spotify_web/spotify_auth.cpp
		spotify_web/web_playback_host.h
		spotify_web/web_playback_host.cpp
		spotify_web/spotify_web_api.cpp)
else()
	list(APPEND SPOTIAMP_SRCS tiny_spotify/tiny_spotify.obj)
endif()

if(MSVC)
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /D_CRT_NONSTDC_NO_WARNINGS")
	set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O1 /Ob2 /Oi /Os /Oy /GF /Gy /fp:fast /QIfist")
	string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}") # Disable C++ exceptions
	string(REGEX REPLACE "/GR" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}") # Disable RTTI
endif()

include_directories(. tiny_spotify spotify_web)
add_executable(spotiamp WIN32 ${SPOTIAMP_SRCS})
add_definitions(-D_CRT_SECURE_NO_WARNINGS -D_UNICODE -DUNICODE)

if(USE_WEB_API)
	add_definitions(-DUSE_WEB_API=1)
endif()

if(SPOTIAMP_DEBUG_LOG)
	add_definitions(-DSPOTIAMP_DEBUG_LOG=1)
endif()

if(MSVC)
	set_property(TARGET spotiamp APPEND PROPERTY LINK_FLAGS "/NXCOMPAT:NO  /SAFESEH:NO")
elseif(MINGW)
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-exceptions -fno-rtti -fpermissive")
	target_link_options(spotiamp PRIVATE -static-libgcc -static-libstdc++ -mwindows)
	target_link_libraries(spotiamp PRIVATE
		ws2_32
		wininet
		msimg32
		shlwapi
		windowscodecs
		winmm
		msacm32
		ole32
		uuid
		gdi32
		user32
		comdlg32
		shell32
		advapi32
		crypt32)
endif()