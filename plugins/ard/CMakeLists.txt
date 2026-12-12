# remmina-plugin-ard - a plugin for The Remmina GTK+ Remote Desktop Client
#
# Copyright (C) 2026 Remmina ARD plugin authors
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor,
# Boston, MA  02110-1301, USA.
#
# In addition, as a special exception, the copyright holders give
# permission to link the code of portions of this program with the
# OpenSSL library under certain conditions as described in each
# individual source file, and distribute linked combinations
# including the two.
#
# This plugin is based on the work, uses concepts and findings of the iShareScreen
# project (https://github.com/renegadelink/iShareScreen)



set(REMMINA_PLUGIN_ARD_SRCS
	ard.c
	ard_protocol.c
	ard_crypto.c
	ard_media.c
	ard_srtp.c
	ard_avc.c
	ard_decode.c
	ard_audio.c
	ard_sink.c
)

add_library(remmina-plugin-ard MODULE ${REMMINA_PLUGIN_ARD_SRCS})
set_target_properties(remmina-plugin-ard PROPERTIES PREFIX "")
set_target_properties(remmina-plugin-ard PROPERTIES NO_SONAME 1)

include_directories(${REMMINA_COMMON_INCLUDE_DIRS})

# ── FFmpeg (video H.264 path) ─────────────────────────────────────────
# The audio (AAC-ELD-SBR) decode is NOT on FFmpeg any more: it uses
# Fraunhofer libfdk-aac loaded at RUN TIME with dlopen() (see
# ard_audio.c / FDK_AAC.md), so it is an optional, separately-shipped
# dependency and adds no NEEDED entry here.  FFmpeg remains a hard
# NEEDED dependency for the video path only (H.264: libavcodec;
# downscale: libswscale).
#
# Headers: libswscale is only in the workspace prefix (no system -dev
# package on noble); libavutil/libavcodec headers are in the system
# multilib include dir.
#
# Link: we bind to the runtime .so by exact soname. Noble (24.04) ships
# .so.7/.so.58/.so.60; other releases differ. Override via:
#   -DARD_FFMPEG_SWSCALE_LIB="/path/to/libswscale.so.X"
#   -DARD_FFMPEG_AVUTIL_LIB="/path/to/libavutil.so.X"
#   -DARD_FFMPEG_AVCODEC_LIB="/path/to/libavcodec.so.X"
# or pass plain soname links:
#   -DARD_FFMPEG_SWSCALE_LIB="-l:libswscale.so.8"

set(_ard_ffmpeg_swscale_inc
	"${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/prefix/usr/include/x86_64-linux-gnu"
	/usr/include/x86_64-linux-gnu)
target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	${_ard_ffmpeg_swscale_inc}
	/usr/include/x86_64-linux-gnu
)

# Defaults: noble sonames. Override with -DARD_FFMPEG_*_LIB=… for other distros.
if(NOT DEFINED ARD_FFMPEG_SWSCALE_LIB)
	set(ARD_FFMPEG_SWSCALE_LIB "-l:libswscale.so.7")
endif()
if(NOT DEFINED ARD_FFMPEG_AVUTIL_LIB)
	set(ARD_FFMPEG_AVUTIL_LIB "-l:libavutil.so.58")
endif()
if(NOT DEFINED ARD_FFMPEG_AVCODEC_LIB)
	set(ARD_FFMPEG_AVCODEC_LIB "-l:libavcodec.so.60")
endif()

# ── PulseAudio (remote-audio sink, hard link) ─────────────────────────
# libpulse0 is a hard dependency of Remmina itself (RDP audio) and of
# stock desktop targets, so a plain NEEDED is safe. pkg-config `pulse`.
# Headers: prefix (no system libpulse-dev on noble).
find_package(PkgConfig QUIET)
pkg_check_modules(PULSEAUDIO REQUIRED libpulse)
target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	${PULSEAUDIO_INCLUDE_DIRS}
)

# ── Prefix headers (no system -dev package on noble) ──────────────────
# The workspace prefix carries runtime-only headers (e.g. pulse/) that
# have no system lib*-dev on noble; add the bare prefix include dir so
# those resolve.  FFmpeg headers (libavcodec/libavutil/libswscale) live
# in the system multilib include dir above.
target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/prefix/usr/include"
)

# dl: dlopen()/dlsym()/dlerror()/dlclose() for the OPTIONAL libfdk-aac
# (audio) — resolved at run time, so no -lfdk-aac NEEDED entry.
target_link_libraries(remmina-plugin-ard ${REMMINA_COMMON_LIBRARIES} ${OPENSSL_LIBRARIES}
	${PULSEAUDIO_LIBRARIES}
	"${ARD_FFMPEG_SWSCALE_LIB}" "${ARD_FFMPEG_AVUTIL_LIB}" "${ARD_FFMPEG_AVCODEC_LIB}"
	"${CMAKE_DL_LIBS}")

install(TARGETS remmina-plugin-ard DESTINATION ${REMMINA_PLUGINDIR})

install(FILES
    scalable/emblems/org.remmina.Remmina-ard-ssh-symbolic.svg
    scalable/emblems/org.remmina.Remmina-ard-symbolic.svg
    DESTINATION ${APPICONSCALE_EMBLEMS_DIR})

if(WITH_ICON_CACHE)
    gtk_update_icon_cache("${REMMINA_DATADIR}/icons/hicolor")
endif()
