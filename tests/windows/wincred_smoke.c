#include <glib.h>
#include <gmodule.h>
#include <remmina/plugin.h>
#include <windows.h>
#include <wincred.h>

static RemminaSecretPlugin *secret_plugin;

static gboolean register_plugin(RemminaPlugin *plugin)
{
	if (plugin->type != REMMINA_PLUGIN_TYPE_SECRET)
		return FALSE;
	secret_plugin = (RemminaSecretPlugin *)plugin;
	return TRUE;
}

static const gchar *file_get_path(RemminaFile *file)
{
	return (const gchar *)file;
}

int main(int argc, char **argv)
{
	RemminaPluginService service = { 0 };
	RemminaPluginEntryFunc entry;
	if (argc != 2)
		return 1;
	GModule *module = g_module_open(argv[1], 0);
	if (!module || !g_module_symbol(module, "remmina_plugin_entry", (gpointer *)&entry))
		return 1;
	service.register_plugin = register_plugin;
	service.file_get_path = file_get_path;
	if (!entry(&service) || !secret_plugin)
		return 1;
	if (!secret_plugin->init(secret_plugin))
		return 77;

	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), uuid, NULL);
	RemminaFile *file = (RemminaFile *)path;
	const gchar *key = "test-password";
	g_autofree gchar *canonical = g_canonicalize_filename(path, NULL);
	g_autoptr(GChecksum) checksum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(checksum, (const guchar *)canonical, strlen(canonical) + 1);
	g_checksum_update(checksum, (const guchar *)key, strlen(key));
	g_autofree gchar *legacy = g_strdup_printf("Remmina:%s", g_checksum_get_string(checksum));
	g_autofree gunichar2 *legacy_target = g_utf8_to_utf16(legacy, -1, NULL, NULL, NULL);
	CREDENTIALW credential = { 0 };
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = (LPWSTR)legacy_target;
	credential.CredentialBlob = (LPBYTE)"legacy-credential";
	credential.CredentialBlobSize = strlen("legacy-credential");
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	if (!CredWriteW(&credential, 0))
		return 1;
	g_autofree gchar *previous = secret_plugin->get_password(secret_plugin, file, key);

	secret_plugin->store_password(secret_plugin, file, key, "smoke-credential");
	g_autofree gchar *first = secret_plugin->get_password(secret_plugin, file, key);
	secret_plugin->store_password(secret_plugin, file, key, "updated-credential");
	g_autofree gchar *second = secret_plugin->get_password(secret_plugin, file, key);
	secret_plugin->delete_password(secret_plugin, file, key);
	g_autofree gchar *deleted = secret_plugin->get_password(secret_plugin, file, key);
	return g_strcmp0(previous, "legacy-credential") || g_strcmp0(first, "smoke-credential") ||
	       g_strcmp0(second, "updated-credential") || deleted != NULL;
}
