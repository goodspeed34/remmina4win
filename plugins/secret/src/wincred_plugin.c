/*
 * Remmina - The GTK+ Remote Desktop Client
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include <glib.h>
#include <glib/gi18n-lib.h>
#include <gmodule.h>
#include <remmina/plugin.h>
#include <windows.h>
#include <wincred.h>

static RemminaPluginService *remmina_plugin_service;

static gunichar2 *remmina_wincred_target(RemminaFile *file, const gchar *key, const gchar *prefix)
{
	const gchar *path = remmina_plugin_service->file_get_path(file);
	if (!path || !key)
		return NULL;
	g_autofree gchar *canonical = g_canonicalize_filename(path, NULL);
	g_autoptr(GChecksum) checksum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(checksum, (const guchar *)canonical, strlen(canonical) + 1);
	g_checksum_update(checksum, (const guchar *)key, strlen(key));
	g_autofree gchar *target = g_strdup_printf("%s:%s", prefix, g_checksum_get_string(checksum));
	return g_utf8_to_utf16(target, -1, NULL, NULL, NULL);
}

static gboolean remmina_wincred_available(RemminaSecretPlugin *plugin)
{
	DWORD persistence[CRED_TYPE_MAXIMUM] = { 0 };
	return CredGetSessionTypes(G_N_ELEMENTS(persistence), persistence) &&
	       persistence[CRED_TYPE_GENERIC] >= CRED_PERSIST_LOCAL_MACHINE;
}

static void remmina_wincred_store(RemminaSecretPlugin *plugin, RemminaFile *file, const gchar *key, const gchar *password)
{
	g_autofree gunichar2 *target = remmina_wincred_target(file, key, REMMINA_APP_NAME);
	if (!target || !password)
		return;
	gsize size = strlen(password);
	if (size > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
		g_warning("Credential exceeds the Windows Credential Manager size limit");
		return;
	}
	CREDENTIALW credential = { 0 };
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = (LPWSTR)target;
	credential.CredentialBlobSize = (DWORD)size;
	credential.CredentialBlob = (LPBYTE)password;
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	if (!CredWriteW(&credential, 0))
		g_warning("CredWriteW failed with error %lu", GetLastError());
}

static gchar *remmina_wincred_get(RemminaSecretPlugin *plugin, RemminaFile *file, const gchar *key)
{
	g_autofree gunichar2 *target = remmina_wincred_target(file, key, REMMINA_APP_NAME);
	PCREDENTIALW credential = NULL;
	if (!target)
		return NULL;
	if (!CredReadW((LPCWSTR)target, CRED_TYPE_GENERIC, 0, &credential)) {
		g_autofree gunichar2 *legacy = remmina_wincred_target(file, key, "Remmina");
		if (!legacy || !CredReadW((LPCWSTR)legacy, CRED_TYPE_GENERIC, 0, &credential))
			return NULL;
	}
	gchar *password = g_strndup((const gchar *)credential->CredentialBlob, credential->CredentialBlobSize);
	if (credential->CredentialBlobSize > 0)
		SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
	CredFree(credential);
	return password;
}

static void remmina_wincred_delete(RemminaSecretPlugin *plugin, RemminaFile *file, const gchar *key)
{
	g_autofree gunichar2 *target = remmina_wincred_target(file, key, REMMINA_APP_NAME);
	if (target && !CredDeleteW((LPCWSTR)target, CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
		g_warning("CredDeleteW failed with error %lu", GetLastError());
	g_autofree gunichar2 *legacy = remmina_wincred_target(file, key, "Remmina");
	if (legacy && !CredDeleteW((LPCWSTR)legacy, CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
		g_warning("CredDeleteW failed with error %lu", GetLastError());
}

static RemminaSecretPlugin remmina_plugin_wincred = {
	REMMINA_PLUGIN_TYPE_SECRET,
	"wincred",
	N_("Secured password storage in Windows Credential Manager"),
	GETTEXT_PACKAGE,
	VERSION,
	2000,
	remmina_wincred_available,
	remmina_wincred_available,
	remmina_wincred_store,
	remmina_wincred_get,
	remmina_wincred_delete
};

G_MODULE_EXPORT gboolean remmina_plugin_entry(RemminaPluginService *service)
{
	remmina_plugin_service = service;
	return service->register_plugin((RemminaPlugin *)&remmina_plugin_wincred);
}
