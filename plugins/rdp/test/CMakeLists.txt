# remmina-plugin-rdp - The GTK+ Remote Desktop Client
#
# Copyright (C) 2026 Antenore Gatta, Giovanni Panozzo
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

# The protected connection-file helpers depend on GLib alone, so the test
# links them directly and needs neither FreeRDP nor a display.
add_executable(test-rdp-rdpw test_rdp_rdpw.c ../rdp_rdpw.c)
target_include_directories(test-rdp-rdpw PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(test-rdp-rdpw SYSTEM PRIVATE ${REMMINA_COMMON_INCLUDE_DIRS})
target_link_libraries(test-rdp-rdpw ${REMMINA_COMMON_LIBRARIES})

add_test(NAME rdp-rdpw
         COMMAND test-rdp-rdpw ${CMAKE_CURRENT_SOURCE_DIR}/synthetic-avd.rdpw)
