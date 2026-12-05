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

# ── FFmpeg (media path) ──────────────────────────────────────────────
# Discovered via pkg-config — no hard-coded sonames or include dirs.
# Works on any distro that ships the FFmpeg -dev packages:
#   Ubuntu 22.04 (jammy): libavutil56 / libavcodec58 / libswscale5
#   Ubuntu 24.04 (noble): libavutil58 / libavcodec60 / libswscale7
#   … and newer releases. The -dev packages provide the unversioned
# linker symlinks and the .pc files, so the installed major version is
# picked up automatically.
find_package(PkgConfig REQUIRED)
pkg_check_modules(ARD_FFMPEG REQUIRED libavutil libavcodec libswscale)

target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	${ARD_FFMPEG_INCLUDE_DIRS})
target_link_directories(remmina-plugin-ard PRIVATE
	${ARD_FFMPEG_LIBRARY_DIRS})

# ── PulseAudio (remote-audio sink) ───────────────────────────────────
# Hard link — libpulse0 is a hard dependency of Remmina itself (RDP
# audio).  pkg-config module `libpulse`.
pkg_check_modules(ARD_PULSE REQUIRED libpulse)

# ── libfdk-aac (remote-audio decode) ─────────────────────────────────
# Loaded at RUN TIME with dlopen() (ard_audio.c) and is OPTIONAL — no
# header, no NEEDED entry — so the plugin builds and runs without it
# (video/GUI unaffected; remote audio simply off).  Only dlopen()/dlsym()
# are needed at build time (see -ldl below).  See FDK_AAC.md.

target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	${ARD_PULSE_INCLUDE_DIRS})
target_link_directories(remmina-plugin-ard PRIVATE
	${ARD_PULSE_LIBRARY_DIRS})

target_link_libraries(remmina-plugin-ard ${REMMINA_COMMON_LIBRARIES} ${OPENSSL_LIBRARIES}
	${ARD_PULSE_LIBRARIES} ${ARD_FFMPEG_LIBRARIES} ${CMAKE_DL_LIBS})

install(TARGETS remmina-plugin-ard DESTINATION ${REMMINA_PLUGINDIR})

install(FILES
    scalable/emblems/org.remmina.Remmina-ard-ssh-symbolic.svg
    scalable/emblems/org.remmina.Remmina-ard-symbolic.svg
    DESTINATION ${APPICONSCALE_EMBLEMS_DIR})

if(WITH_ICON_CACHE)
    gtk_update_icon_cache("${REMMINA_DATADIR}/icons/hicolor")
endif()
