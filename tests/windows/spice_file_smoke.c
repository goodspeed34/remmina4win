#include <glib.h>
#include <glib/gstdio.h>
#include <gmodule.h>
#include <remmina/plugin.h>

static RemminaFilePlugin *file_plugin;

static gboolean register_plugin(RemminaPlugin *plugin)
{
	if (plugin->type == REMMINA_PLUGIN_TYPE_FILE)
		file_plugin = (RemminaFilePlugin *)plugin;
	return TRUE;
}

static RemminaFile *file_new(void)
{
	return (RemminaFile *)g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static void file_set_string(RemminaFile *file, const gchar *key, const gchar *value)
{
	g_hash_table_replace((GHashTable *)file, g_strdup(key), g_strdup(value));
}

static const gchar *file_get_string(RemminaFile *file, const gchar *key)
{
	return g_hash_table_lookup((GHashTable *)file, key);
}

static void file_set_int(RemminaFile *file, const gchar *key, gint value)
{
	g_autofree gchar *text = g_strdup_printf("%d", value);
	file_set_string(file, key, text);
}

static gint file_get_int(RemminaFile *file, const gchar *key, gint fallback)
{
	const gchar *value = file_get_string(file, key);
	return value ? (gint)g_ascii_strtoll(value, NULL, 10) : fallback;
}

int main(int argc, char **argv)
{
	RemminaPluginService service = { 0 };
	RemminaPluginEntryFunc entry;
	if (argc != 2)
		return 1;
	GModule *module = g_module_open(argv[1], 0);
	g_assert_nonnull(module);
	g_assert_true(g_module_symbol(module, "remmina_plugin_entry", (gpointer *)&entry));
	service.register_plugin = register_plugin;
	service.file_new = file_new;
	service.file_set_string = file_set_string;
	service.file_get_string = file_get_string;
	service.file_set_int = file_set_int;
	service.file_get_int = file_get_int;
	g_assert_true(entry(&service));
	g_assert_nonnull(file_plugin);

	g_autofree gchar *dir = g_dir_make_tmp("remmina-spice-XXXXXX", NULL);
	g_assert_nonnull(dir);
	g_autofree gchar *input = g_build_filename(dir, "input.vv", NULL);
	g_autofree gchar *output = g_build_filename(dir, "output.vv", NULL);
	const gchar *contents = "[virt-viewer]\ntype=spice\nhost=2001:db8::1\nport=0\ntls-port=5901\n"
		"title=Remote\\nDesktop\nca=certificate\\ncontent\nhost-subject=CN=remote\npassword=one-time\nfullscreen=1\n";
	gsize utf16_len;
	g_autofree gchar *utf16 = g_convert(contents, -1, "UTF-16", "UTF-8", NULL, &utf16_len, NULL);
	g_assert_nonnull(utf16);
	g_assert_true(g_file_set_contents(input, utf16, utf16_len, NULL));
	g_assert_true(file_plugin->import_test_func(file_plugin, input));
	RemminaFile *file = file_plugin->import_func(file_plugin, input);
	g_assert_nonnull(file);
	g_assert_cmpstr(file_get_string(file, "server"), ==, "[2001:db8::1]:5901");
	g_assert_cmpstr(file_get_string(file, "password"), ==, "one-time");
	g_assert_cmpint(file_get_int(file, "disablepasswordstoring", 0), ==, 1);
	g_assert_true(file_plugin->export_func(file_plugin, file, output));
	RemminaFile *roundtrip = file_plugin->import_func(file_plugin, output);
	g_assert_nonnull(roundtrip);
	g_assert_cmpstr(file_get_string(roundtrip, "server"), ==, "[2001:db8::1]:5901");
	g_assert_cmpstr(file_get_string(roundtrip, "name"), ==, "Remote\nDesktop");
	g_assert_cmpstr(file_get_string(roundtrip, "spice_ca"), ==, "certificate\ncontent");
	g_assert_cmpstr(file_get_string(roundtrip, "spice_cert_subject"), ==, "CN=remote");
	g_assert_cmpint(file_get_int(roundtrip, "usetls", 0), ==, 1);
	g_assert_cmpint(file_get_int(roundtrip, "viewmode", 0), ==, 2);
	g_assert_null(file_get_string(roundtrip, "password"));
	g_hash_table_unref((GHashTable *)file);
	g_hash_table_unref((GHashTable *)roundtrip);

	const gchar *invalid[] = { "bogus", "65536", "-2" };
	for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
		g_autofree gchar *value = g_strdup_printf("[virt-viewer]\nhost=localhost\nport=5900\ntls-port=%s\n", invalid[i]);
		g_assert_true(g_file_set_contents(input, value, -1, NULL));
		g_assert_null(file_plugin->import_func(file_plugin, input));
	}
	g_remove(input);
	g_remove(output);
	g_rmdir(dir);
	return 0;
}
