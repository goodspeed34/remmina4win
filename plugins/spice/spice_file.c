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

	if (g_ascii_strcasecmp(ext, "vv") == 0)
		return TRUE;

	return FALSE;
}


RemminaFile *remmina_spice_file_import(RemminaFilePlugin *plugin, const gchar *from_file)
{
	TRACE_CALL(__func__);
	const gchar *group = "virt-viewer";
	g_autoptr(GKeyFile) keyfile = g_key_file_new();
	g_autofree gchar *contents = NULL;
	g_autofree gchar *converted = NULL;
	gsize length;

	if (!g_file_get_contents(from_file, &contents, &length, NULL))
		return NULL;

	const gchar *data = contents;
	if (length >= 2 &&
	    (((guchar)data[0] == 0xff && (guchar)data[1] == 0xfe) ||
	     ((guchar)data[0] == 0xfe && (guchar)data[1] == 0xff))) {
		converted = g_convert(data, length, "UTF-8", "UTF-16", NULL, &length, NULL);
		if (!converted)
			return NULL;
		data = converted;
	} else if (length >= 3 && memcmp(data, "\xef\xbb\xbf", 3) == 0) {
		data += 3;
		length -= 3;
	}

	if (!g_key_file_load_from_data(keyfile, data, length, G_KEY_FILE_NONE, NULL))
		return NULL;

	g_autofree gchar *type = g_key_file_get_string(keyfile, group, "type", NULL);
	g_autofree gchar *host = g_key_file_get_string(keyfile, group, "host", NULL);
	if ((type && g_ascii_strcasecmp(type, "spice") != 0) || !host || !*host)
		return NULL;

	gint tls_port = g_key_file_get_integer(keyfile, group, "tls-port", NULL);
	gint port = g_key_file_get_integer(keyfile, group, "port", NULL);
	gboolean tls = tls_port > 0 && tls_port <= 65535;
	if (tls)
		port = tls_port;

	g_autofree gchar *server = NULL;
	if (port > 0 && port <= 65535) {
		if (strchr(host, ':') && host[0] != '[')
			server = g_strdup_printf("[%s]:%d", host, port);
		else
			server = g_strdup_printf("%s:%d", host, port);
	} else {
		server = g_strdup(host);
	}

	RemminaFile *remminafile = remmina_plugin_service->file_new();
	g_autofree gchar *title = g_key_file_get_string(keyfile, group, "title", NULL);
	remmina_plugin_service->file_set_string(remminafile, "server", server);
	remmina_plugin_service->file_set_string(remminafile, "name", title ? title : server);
	remmina_plugin_service->file_set_string(remminafile, "protocol", "SPICE");
	remmina_plugin_service->file_set_int(remminafile, "usetls", tls);
	remmina_plugin_service->file_set_int(remminafile, "viewmode",
		g_key_file_get_boolean(keyfile, group, "fullscreen", NULL) ||
		g_key_file_get_integer(keyfile, group, "fullscreen", NULL) == 1 ? 2 : 1);

	const gchar *fields[][2] = {
		{ "username", "username" },
		{ "proxy", "proxy" },
		{ "ca", "spice_ca" },
		{ "host-subject", "spice_cert_subject" },
		{ "password", "password" }
	};
	for (gsize i = 0; i < G_N_ELEMENTS(fields); i++) {
		g_autofree gchar *value = g_key_file_get_string(keyfile, group, fields[i][0], NULL);
		if (value)
			remmina_plugin_service->file_set_string(remminafile, fields[i][1], value);
	}
	if (g_key_file_has_key(keyfile, group, "password", NULL))
		remmina_plugin_service->file_set_int(remminafile, "disablepasswordstoring", TRUE);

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
                    fprintf(fp, "%s=%s\r\n",
                            remmina_plugin_service->file_get_int(remminafile, "usetls", FALSE) ? "tls-port" : "port", port);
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
