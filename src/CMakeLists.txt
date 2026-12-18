# src/remmina - The GTK+ Remote Desktop Client
#
# Copyright (C) 2011 Marc-Andre Moreau
# Copyright (C) 2014-2015 Antenore Gatta, Fabio Castelli, Giovanni Panozzo
# Copyright (C) 2016-2023 Antenore Gatta, Giovanni Panozzo
#
# This program is free software; you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation; either version 2 of the License, or (at your option) any later
# version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
# details.
#
# You should have received a copy of the GNU General Public License along with
# this program; if not, write to the Free Software Foundation, Inc., 51 Franklin
# Street, Fifth Floor, Boston, MA  02110-1301, USA.
#
# In addition, as a special exception, the copyright holders give permission to
# link the code of portions of this program with the OpenSSL library under
# certain conditions as described in each individual source file, and distribute
# linked combinations including the two. You must obey the GNU General Public
# License in all respects for all of the code used other than OpenSSL. If you
# modify file(s) with this exception, you may extend this exception to your
# version of the file(s), but you are not obligated to do so. If you do not wish
# to do so, delete this exception statement from your version. If you delete
# this exception statement from all source files in the program, then also
# delete it here.

list(
  APPEND
  REMMINA_SRCS
  "remmina_about.c"
  "remmina_about.h"
  "remmina_applet_menu.c"
  "remmina_applet_menu.h"
  "remmina_applet_menu_item.c"
  "remmina_applet_menu_item.h"
  "remmina_avahi.c"
  "remmina_avahi.h"
  "remmina.c"
  "remmina.h"
  "remmina_bug_report.c"
  "remmina_bug_report.h"
  "remmina_chat_window.c"
  "remmina_chat_window.h"
  "remmina_crypt.c"
  "remmina_crypt.h"
  "remmina_exec.c"
  "remmina_exec.h"
  "remmina_file.c"
  "remmina_file_editor.c"
  "remmina_file_editor.h"
  "remmina_file.h"
  "remmina_file_manager.c"
  "remmina_file_manager.h"
  "remmina_ftp_client.c"
  "remmina_ftp_client.h"
  "remmina_icon.c"
  "remmina_icon.h"
  "remmina_key_chooser.c"
  "remmina_key_chooser.h"
  "remmina_log.c"
  "remmina_log.h"
  "remmina_main.c"
  "remmina_main.h"
  "remmina_monitor.c"
  "remmina_monitor.h"
  "remmina_marshals.c"
  "remmina_marshals.h"
  "remmina_marshals.list"
  "remmina_masterthread_exec.c"
  "remmina_masterthread_exec.h"
  "remmina_message_panel.c"
  "remmina_message_panel.h"
  "remmina_plugin_manager.c"
  "remmina_plugin_manager.h"
  "remmina_plugin_native.c"
  "remmina_plugin_native.h"
  "remmina_ext_exec.c"
  "remmina_ext_exec.h"
  "remmina_passwd.c"
  "remmina_passwd.h"
  "remmina_paths.h"
  "remmina_pref.c"
  "remmina_pref_dialog.c"
  "remmina_pref_dialog.h"
  "remmina_pref.h"
  "remmina_protocol_widget.c"
  "remmina_protocol_widget.h"
  "remmina_public.c"
  "remmina_public.h"
  "remmina_scrolled_viewport.c"
  "remmina_scrolled_viewport.h"
  "remmina_sftp_client.c"
  "remmina_sftp_client.h"
  "remmina_sftp_plugin.c"
  "remmina_sftp_plugin.h"
  "remmina_sodium.c"
  "remmina_sodium.h"
  "remmina_curl_connector.c"
  "remmina_curl_connector.h"
  "remmina_ssh.c"
  "remmina_ssh.h"
  "remmina_ssh_plugin.c"
  "remmina_ssh_plugin.h"
  "remmina_string_array.c"
  "remmina_string_array.h"
  "remmina_string_list.c"
  "remmina_string_list.h"
  "remmina_unlock.c"
  "remmina_unlock.h"
  "remmina_utils.c"
  "remmina_utils.h"
  "remmina_widget_pool.c"
  "remmina_widget_pool.h"
  "remmina_external_tools.c"
  "remmina_external_tools.h"
  "remmina_sysinfo.h"
  "remmina_sysinfo.c"
  "remmina_theme.h"
  "remmina_theme.c"
  "rcw_platform_kde.c"
  "rcw_platform_kde.h"
  "rcw_platform.c"
  "rcw_platform.h"
  "rcw.c"
  "rcw.h"
  "remmina_mpchange.c"
  "remmina_mpchange.h"
  "remmina_scheduler.c"
  "remmina_scheduler.h"
  "remmina_info.c"
  "remmina_info.h"
  "resources.c")

set(RESOURCE_LIST
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_about.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_bug_report.glade
	${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_file_editor.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_key_chooser.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_main.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_mpc.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_info.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_passwd.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_preferences.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_search.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_search_popover.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_snap_info_dialog.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_spinner.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_string_list.glade
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/remmina_unlock.glade)
message(DEBUG "Source list set to: " ${REMMINA_SRCS})

compile_gresources(
  RESOURCE_FILE
  XML_OUT
  TYPE
  EMBED_C
  PREFIX
  /org/remmina/Remmina/src
  SOURCE_DIR
  ${CMAKE_CURRENT_SOURCE_DIR}
  RESOURCES
  ${RESOURCE_LIST})

add_custom_target(resource DEPENDS ${RESOURCE_FILE})
if(WIN32)
  enable_language(RC)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(REMMINA_WINDOWS_ICON "${CMAKE_CURRENT_BINARY_DIR}/remmina.ico")
  set(REMMINA_WINDOWS_RESOURCE "${CMAKE_CURRENT_BINARY_DIR}/remmina.rc")
  foreach(size 16 32 48 64 128 256)
    list(APPEND REMMINA_WINDOWS_ICON_IMAGES
         "${CMAKE_SOURCE_DIR}/data/desktop/${size}x${size}/apps/${REMMINA_APP_ID}.png")
  endforeach()
  add_custom_command(OUTPUT "${REMMINA_WINDOWS_ICON}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/packaging/windows/generate_icon.py"
            "${REMMINA_WINDOWS_ICON}" ${REMMINA_WINDOWS_ICON_IMAGES}
    DEPENDS "${CMAKE_SOURCE_DIR}/packaging/windows/generate_icon.py" ${REMMINA_WINDOWS_ICON_IMAGES}
    VERBATIM)
  add_custom_target(remmina_windows_icon DEPENDS "${REMMINA_WINDOWS_ICON}")
  configure_file("${CMAKE_SOURCE_DIR}/packaging/windows/remmina.rc.in" "${REMMINA_WINDOWS_RESOURCE}" @ONLY)
  set_source_files_properties("${REMMINA_WINDOWS_RESOURCE}" PROPERTIES OBJECT_DEPENDS "${REMMINA_WINDOWS_ICON}")
  list(APPEND REMMINA_SRCS "${REMMINA_WINDOWS_RESOURCE}")
endif()
add_executable(remmina ${REMMINA_SRCS} ${RESOURCE_FILE})
if(WIN32)
  set_target_properties(remmina PROPERTIES WIN32_EXECUTABLE TRUE)
  add_dependencies(remmina remmina_windows_icon)
endif()
add_dependencies(remmina resource)
target_link_libraries(remmina ${GTK_LIBRARIES})
if(MINGW)
  target_link_libraries(remmina -Wl,--export-all-symbols)
elseif(UNIX)
  target_link_libraries(remmina -rdynamic)
endif()

if(WITH_PYTHONLIBS)
  if(PythonLibs_FOUND)
    include_directories(SYSTEM ${PYTHON_INCLUDE_DIRS})
    target_link_libraries(remmina ${PYTHON_LIBRARIES})
  endif()
endif()

if(HAVE_KDE_OUTPUT_ORDER_V1)
	target_sources(remmina PRIVATE ${KDE_OUTPKODE_GENERATED_C})
endif()

if(WITH_MANPAGES)
  install(FILES remmina.1 DESTINATION ${CMAKE_INSTALL_FULL_MANDIR}/man1)
endif()

target_link_libraries(remmina ${CMAKE_THREAD_LIBS_INIT})

if(Intl_FOUND)
  message(STATUS "${CMAKE_SYSTEM_NAME} detected, building with Intl")
  include_directories(SYSTEM ${Intl_INCLUDE_DIRS})
  target_link_libraries(remmina ${Intl_LIBRARIES})
endif()

find_suggested_package(LIBSSH)
if(LIBSSH_FOUND)
  add_definitions(-DHAVE_LIBSSH)
  include_directories(SYSTEM ${LIBSSH_INCLUDE_DIRS})
  target_link_libraries(remmina ${LIBSSH_LIBRARIES})
endif()

if(GCRYPT_FOUND)
  include_directories(SYSTEM ${GCRYPT_INCLUDE_DIRS})
  target_link_libraries(remmina ${GCRYPT_LIBRARIES})
endif()

if(AVAHI_FOUND)
  include_directories(SYSTEM ${AVAHI_INCLUDE_DIRS})
  target_link_libraries(remmina ${AVAHI_LIBRARIES})
endif()

if(OPENSSL_FOUND)
  include_directories(SYSTEM ${OPENSSL_INCLUDE_DIR})
  target_link_libraries(remmina ${OPENSSL_LIBRARIES})
endif()

option(WITH_VTE "Build with support for VTE" ON)
if(GTK3_FOUND AND WITH_VTE)
  set(_VTE_VERSION_NUMS 2.91 2.90)
  foreach(__VTE_VERSION ${_VTE_VERSION_NUMS})
    set(_VTE_VERSION_NUM ${__VTE_VERSION})
    find_suggested_package(VTE)
    if(VTE_FOUND)
      break()
    endif()
    message(STATUS "VTE ${__VTE_VERSION} not found")
  endforeach()
elseif(WITH_VTE)
  set(_VTE_VERSION_NUM)
  find_package(VTE)
endif()

if(VTE_FOUND)
  add_definitions(-DHAVE_LIBVTE)
  include_directories(SYSTEM ${VTE_INCLUDE_DIRS})
  target_link_libraries(remmina ${VTE_LIBRARIES})
endif()

if(sodium_FOUND)
  message(STATUS "Sodium found")
  message(STATUS "Sodium include dirs ${sodium_INCLUDE_DIR}")
  include_directories(SYSTEM ${sodium_INCLUDE_DIR})
  target_link_libraries(remmina sodium)
endif()

# Default to OFF on macOS since we have native status item support
if(APPLE OR WIN32)
    option(HAVE_LIBAPPINDICATOR "Build with support for status icon. Appindicator is required" OFF)
else()
    option(HAVE_LIBAPPINDICATOR "Build with support for status icon. Appindicator is required" ON)
endif()
if(GTK3_FOUND)
    if(HAVE_LIBAPPINDICATOR)
        find_required_package(APPINDICATOR)
        if(APPINDICATOR_FOUND)
            add_definitions(-DHAVE_LIBAPPINDICATOR)
            include_directories(SYSTEM ${APPINDICATOR_INCLUDE_DIRS})
            target_link_libraries(remmina ${APPINDICATOR_LIBRARIES})
            message(STATUS "AppIndicator library dirs ${APPINDICATOR_LIBRARIES}")
            message(STATUS "AppIndicator include dirs ${APPINDICATOR_INCLUDE_DIRS}")
        else()
            message(FATAL_ERROR "AppIndicator not found")
        endif()
    endif()
  find_required_package(JSONGLIB)
  if(JSONGLIB_FOUND)
    include_directories(SYSTEM ${JSONGLIB_INCLUDE_DIRS})
    target_link_libraries(remmina ${JSONGLIB_LIBRARIES})
  else()
    message(FATAL_ERROR "json-glib library not found")
  endif()
endif()

find_required_package(CURL)
if(NOT CURL_FOUND)
  message(FATAL_ERROR "libcurl not found")
else()
  include_directories(SYSTEM ${CURL_INCLUDE_DIRS})
  target_link_libraries(remmina ${CURL_LIBRARIES})
endif()

find_required_package(PCRE2)
if(NOT PCRE2_FOUND)
  message(FATAL_ERROR "libpcre2 library not found")
endif()
include_directories(SYSTEM ${PCRE2_INCLUDE_DIRS})

if(UNIX)
  add_subdirectory(external_tools)
endif()

install(TARGETS remmina DESTINATION ${CMAKE_INSTALL_BINDIR})
if(WIN32)
  get_target_property(REMMINA_CLI_SRCS remmina SOURCES)
  get_target_property(REMMINA_CLI_LIBRARIES remmina LINK_LIBRARIES)
  add_executable(remmina-cli ${REMMINA_CLI_SRCS})
  add_dependencies(remmina-cli resource remmina_windows_icon)
  target_link_libraries(remmina-cli ${REMMINA_CLI_LIBRARIES})
  install(TARGETS remmina-cli DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(
  DIRECTORY include/remmina/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/remmina
  COMPONENT Development
  FILES_MATCHING
  PATTERN "*.h")

add_definitions(-DG_LOG_DOMAIN="remmina")
