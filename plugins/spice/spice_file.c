/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2010-2011 Vic Lee
 * Copyright (C) 2017-2023 Antenore Gatta, Giovanni Panozzo
 * Copyright (C) 2023-2024 Hiroyuki Tanaka, Sunil Bhat
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 *  In addition, as a special exception, the copyright holders give
 *  permission to link the code of portions of this program with the
 *  OpenSSL library under certain conditions as described in each
 *  individual source file, and distribute linked combinations
 *  including the two.
 *  You must obey the GNU General Public License in all respects
 *  for all of the code used other than OpenSSL. *  If you modify
 *  file(s) with this exception, you may extend this exception to your
 *  version of the file(s), but you are not obligated to do so. *  If you
 *  do not wish to do so, delete this exception statement from your
 *  version. *  If you delete this exception statement from all source
 *  files in the program, then also delete it here.
 *
 */

#include "remmina/plugin.h"
#include "spice_plugin.h"
#include "spice_file.h"


gboolean remmina_spice_file_import_test(RemminaFilePlugin *plugin, const gchar *from_file)
{
	TRACE_CALL(__func__);
	gchar *ext;

	ext = strrchr(from_file, '.');

	if (!ext)
		return FALSE;

	ext++;

	if (g_strcmp0(ext, "vv") == 0)
		return TRUE;

	return FALSE;
}


static void remmina_spice_file_import_field(RemminaFile *remminafile, const gchar *key, const gchar *value, char *host, gsize host_size, char *port, gsize port_size)
{
	TRACE_CALL(__func__);
	int viewmode = 0;

	if (g_strcmp0(key, "fullscreen") == 0) {
		viewmode = atoi(value);
		if (viewmode == 1) {
			viewmode = 2;
		} else {
			viewmode = 1;
		}
		remmina_plugin_service->file_set_int(remminafile, "viewmode", viewmode);
	} else if (g_strcmp0(key, "username") == 0) {
		remmina_plugin_service->file_set_string(remminafile, "username", value);
	} else if (g_strcmp0(key, "title") == 0) {
		remmina_plugin_service->file_set_string(remminafile, "name", value);
	} else if (g_strcmp0(key, "proxy") == 0) {
		remmina_plugin_service->file_set_string(remminafile, "proxy", value);
	} else if (g_strcmp0(key, "host") == 0) {
		g_strlcpy(host, value, host_size);
	} else if (g_strcmp0(key, "port") == 0) {
		g_strlcpy(port, value, port_size);
	}
}


static RemminaFile *remmina_spice_file_import_channel(GIOChannel *channel)
{
	TRACE_CALL(__func__);
	gchar *p;
	gchar *raw = NULL;
	gsize raw_len = 0;
	gchar *utf8_content = NULL;
	gchar **lines = NULL;
	GError *error = NULL;
	RemminaFile *remminafile;

	if (g_io_channel_set_encoding(channel, NULL, &error) != G_IO_STATUS_NORMAL) {
		g_print("g_io_channel_set_encoding: %s\n", error ? error->message : "unknown error");
		g_clear_error(&error);
		return NULL;
	}

	// Read raw bytes and convert UTF-16 explicitly via g_convert() to avoid
	// GLib's g_io_channel_read_line() assertion abort on malformed UTF-16 input.
	if (g_io_channel_read_to_end(channel, &raw, &raw_len, &error) != G_IO_STATUS_NORMAL) {
		g_print("g_io_channel_read_to_end: %s\n", error ? error->message : "unknown error");
		g_clear_error(&error);
		g_free(raw);
		return NULL;
	}

	if (raw_len >= 2 && (guchar)raw[0] == 0xFF && (guchar)raw[1] == 0xFE) {
		utf8_content = g_convert(raw + 2, raw_len - 2, "UTF-8", "UTF-16LE", NULL, NULL, &error);
		g_free(raw);
		if (utf8_content == NULL) {
			g_print("g_convert(UTF-16LE): %s\n", error ? error->message : "unknown error");
			g_clear_error(&error);
			return NULL;
		}
	} else if (raw_len >= 2 && (guchar)raw[0] == 0xFE && (guchar)raw[1] == 0xFF) {
		utf8_content = g_convert(raw + 2, raw_len - 2, "UTF-8", "UTF-16BE", NULL, NULL, &error);
		g_free(raw);
		if (utf8_content == NULL) {
			g_print("g_convert(UTF-16BE): %s\n", error ? error->message : "unknown error");
			g_clear_error(&error);
			return NULL;
		}
	} else {
		if (!g_utf8_validate(raw, raw_len, NULL)) {
			g_print("remmina_spice_file_import_channel: invalid UTF-8 input\n");
			g_free(raw);
			return NULL;
		}
		utf8_content = raw;
	}

	remminafile = remmina_plugin_service->file_new();

	// host and port are stored separately in vv file, so save each as we get to it to append
	// together in the remmina server format
	char host[200] = "";
	char port[10] = "";
	char final[210] = "";

	lines = g_strsplit(utf8_content, "\n", -1);
	for (gsize i = 0; lines && lines[i] != NULL; i++) {
		gchar *line = lines[i];
		gsize line_len = strlen(line);
		if (line_len > 0 && line[line_len - 1] == '\r') {
			line[line_len - 1] = '\0';
		}

		p = strchr(line, '=');
		if (p) {
			*p++ = '\0';
			remmina_spice_file_import_field(remminafile, line, p, host, sizeof(host), port, sizeof(port));
		}
	}
	g_strfreev(lines);
	g_free(utf8_content);

	if (port[0] != '\0') {
		g_snprintf(final, sizeof(final), "%s%s", host, port);
		remmina_plugin_service->file_set_string(remminafile, "server", final);
	} else {
		remmina_plugin_service->file_set_string(remminafile, "server", host);
	}

	if (remmina_plugin_service->file_get_string(remminafile, "name") == NULL) {
		remmina_plugin_service->file_set_string(remminafile, "name",
							remmina_plugin_service->file_get_string(remminafile, "server"));
	}

	remmina_plugin_service->file_set_string(remminafile, "protocol", "SPICE");

	return remminafile;
}




RemminaFile *remmina_spice_file_import(RemminaFilePlugin *plugin,const gchar *from_file)
{
	TRACE_CALL(__func__);
	GIOChannel *channel;
	GError *error = NULL;
	RemminaFile *remminafile;

	channel = g_io_channel_new_file(from_file, "r", &error);

	if (channel == NULL) {
		g_print("Failed to import %s: %s\n", from_file, error->message);
		return NULL;
	}

	remminafile = remmina_spice_file_import_channel(channel);
	g_io_channel_shutdown(channel, TRUE, &error);

	return remminafile;
}



static gboolean remmina_spice_file_export_channel(RemminaFile *remminafile, FILE *fp)
{
	TRACE_CALL(__func__);
    const gchar *unix_string = "unix://";
	int w;

	fprintf(fp, "[virt-viewer]\r\n");
    fprintf(fp, "type=spice\r\n");
    const gchar* cs = remmina_plugin_service->file_get_string(remminafile, "server");
    if (cs){
        if(strncmp(cs, unix_string, strlen(unix_string)) == 0){
            fprintf(fp, "host=%s\r\n", cs);
        }
        else {
            g_autofree gchar* s = g_strdup(cs);
            if (s) {
                const gchar* host = s;
                gchar* sep = strchr(s, ':');
                const gchar* port = NULL;
                if (sep) {
                    *sep++ = '\0';
                    port = sep;
                }
                if (port){
                    fprintf(fp, "host=%s\r\n", host);
                    fprintf(fp, "port=%s\r\n", port);
                }
                else{
                    fprintf(fp, "host=%s\r\n", host);
                }
            }
        }
        
    }

    w = remmina_plugin_service->file_get_int(remminafile, "viewmode", 0);
    if (w >= 2){
         fprintf(fp, "fullscreen=%d\r\n", 1);
    }
    else{
        fprintf(fp, "fullscreen=%d\r\n", 0);
    }
    cs = remmina_plugin_service->file_get_string(remminafile, "username");
    if (cs) {
        fprintf(fp, "username=%s\r\n", cs);
    }
    cs = remmina_plugin_service->file_get_string(remminafile, "name");
    if (cs) {
        fprintf(fp, "title=%s\r\n", cs);
    }
    cs = remmina_plugin_service->file_get_string(remminafile, "proxy");
    if (cs) {
        fprintf(fp, "proxy=%s\r\n", cs);
    }
    

	return TRUE;
}


gboolean remmina_spice_file_export_test(RemminaFilePlugin *plugin, RemminaFile *remminafile)
{
	TRACE_CALL(__func__);
	if (g_strcmp0(remmina_plugin_service->file_get_string(remminafile, "protocol"), "SPICE") == 0)
		return TRUE;

	return FALSE;
}



gboolean remmina_spice_file_export(RemminaFilePlugin *plugin, RemminaFile *remminafile, const gchar *to_file)
{
	TRACE_CALL(__func__);
	FILE *fp;
	gboolean ret;

	fp = g_fopen(to_file, "w+");

	if (fp == NULL) {
		g_print("Failed to export %s\n", to_file);
		return FALSE;
	}

	ret = remmina_spice_file_export_channel(remminafile, fp);
	fclose(fp);

	return ret;
}
