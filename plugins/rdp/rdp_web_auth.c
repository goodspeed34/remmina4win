/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2010-2011 Vic Lee
 * Copyright (C) 2014-2015 Antenore Gatta, Fabio Castelli, Giovanni Panozzo
 * Copyright (C) 2016-2023 Antenore Gatta, Giovanni Panozzo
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

#include "rdp_web_auth.h"

#ifdef WITH_SSO_MIB
#include "rdp_sso_mib.h"
#include "rdp_plugin.h"

static BOOL remmina_sso_mib_try_access_token(freerdp *instance, AccessTokenType tokenType,
                                              char **token, size_t count,
                                              const char *scope, const char *req_cnf)
{
	rfContext *rfi = (rfContext *)instance->context;

	if (!rfi->sso_mib)
		rfi->sso_mib = remmina_sso_mib_new();

	if (!rfi->sso_mib)
		return FALSE;

	return remmina_sso_mib_get_access_token(rfi->sso_mib, instance, tokenType, token,
	                                         count, scope, req_cnf);
}
#endif

#ifdef WITH_RDP_AUTH_AAD
#include "rdp_avd_cloud.h"
#include "rdp_plugin.h"
#include "rdp_web_auth_pkcs11.h"
#include <webkit2/webkit2.h>
#include <freerdp/utils/aad.h>
#include <freerdp/crypto/crypto.h>
#include <winpr/custom-crypto.h>
#include <winpr/wtypes.h>
#include <winpr/wlog.h>

#define AUTH_CANCELLED "__AUTH_CANCELLED__"

#define OAUTH_TRANSACTION_TIMEOUT (5 * G_TIME_SPAN_MINUTE)
#define OAUTH_DIALOG_CLOSE_TIMEOUT (10 * G_TIME_SPAN_SECOND)

/*
 * One interactive OAuth authorization. The worker thread that runs
 * remmina_rdp_get_*_access_token() owns the transaction from creation until
 * cleanup. The dialog holds a reference from creation until its "destroy"
 * signal and each idle holds one while it is pending, so the callbacks bound
 * to a dialog always act on the transaction that created it. The transaction
 * keeps the protocol widget alive. "dialog" is only touched on the GTK
 * thread; every other field is guarded by "mutex".
 */
typedef struct {
	gint			ref_count;
	GMutex			mutex;
	GCond			condition;
	RemminaProtocolWidget *gp;
	GtkWidget *		dialog;
	gboolean		dialog_pending;
	gchar *			auth_uri;
	gchar *			token_uri;
	gchar *			expected_redirect;
	gchar *			state;
	gboolean		is_avd;
	gboolean		completed;
	gboolean		closed;
} RemminaOAuthTransaction;

static RemminaOAuthTransaction *oauth_transaction_ref(RemminaOAuthTransaction *transaction)
{
	g_atomic_int_inc(&transaction->ref_count);
	return transaction;
}

static void oauth_transaction_unref(gpointer data)
{
	RemminaOAuthTransaction *transaction = data;

	if (!transaction || !g_atomic_int_dec_and_test(&transaction->ref_count))
		return;
	g_mutex_clear(&transaction->mutex);
	g_cond_clear(&transaction->condition);
	g_free(transaction->auth_uri);
	g_free(transaction->token_uri);
	g_free(transaction->expected_redirect);
	g_free(transaction->state);
	g_object_unref(transaction->gp);
	g_free(transaction);
}

static RemminaOAuthTransaction *oauth_transaction_new(RemminaProtocolWidget *gp, const gchar *auth_uri,
						      const gchar *redirect, const gchar *state)
{
	RemminaOAuthTransaction *transaction = g_new0(RemminaOAuthTransaction, 1);

	transaction->ref_count = 1;
	g_mutex_init(&transaction->mutex);
	g_cond_init(&transaction->condition);
	transaction->gp = g_object_ref(gp);
	transaction->auth_uri = g_strdup(auth_uri);
	transaction->expected_redirect = g_strdup(redirect);
	transaction->state = g_strdup(state);
	return transaction;
}

/* Records the single terminal result of a transaction; later results are ignored. */
static void oauth_transaction_complete(RemminaOAuthTransaction *transaction, const gchar *uri)
{
	g_mutex_lock(&transaction->mutex);
	if (!transaction->completed) {
		transaction->token_uri = g_strdup(uri);
		transaction->completed = TRUE;
		g_cond_broadcast(&transaction->condition);
	}
	g_mutex_unlock(&transaction->mutex);
}

static gchar *oauth_transaction_wait(RemminaOAuthTransaction *transaction)
{
	gint64 deadline = g_get_monotonic_time() + OAUTH_TRANSACTION_TIMEOUT;

	g_mutex_lock(&transaction->mutex);
	while (!transaction->completed &&
	       g_cond_wait_until(&transaction->condition, &transaction->mutex, deadline)) {
	}
	if (!transaction->completed) {
		transaction->token_uri = g_strdup(AUTH_CANCELLED);
		transaction->completed = TRUE;
	}
	gchar *result = g_strdup(transaction->token_uri);
	g_mutex_unlock(&transaction->mutex);
	return result;
}

static void oauth_dialog_destroy_cb(GtkWidget *dialog, RemminaOAuthTransaction *transaction)
{
	g_mutex_lock(&transaction->mutex);
	if (transaction->dialog == dialog)
		transaction->dialog = NULL;
	g_mutex_unlock(&transaction->mutex);
	oauth_transaction_unref(transaction);
}

static gboolean oauth_transaction_close_idle(gpointer data)
{
	RemminaOAuthTransaction *transaction = data;

	g_mutex_lock(&transaction->mutex);
	GtkWidget *dialog = transaction->dialog;
	transaction->dialog = NULL;
	g_mutex_unlock(&transaction->mutex);
	if (dialog)
		gtk_widget_destroy(dialog);
	g_mutex_lock(&transaction->mutex);
	transaction->closed = TRUE;
	g_cond_broadcast(&transaction->condition);
	g_mutex_unlock(&transaction->mutex);
	return G_SOURCE_REMOVE;
}

/*
 * Ends the transaction from the worker thread: any dialog that is still open
 * (for example after a timeout) is destroyed on the GTK thread and the worker
 * waits, bounded, until that has happened. A dialog that has not been shown
 * yet is never shown because the transaction is already completed, and no
 * round-trip to the GTK thread is made when no dialog is live.
 */
static void oauth_transaction_close(RemminaOAuthTransaction *transaction)
{
	gint64 deadline = g_get_monotonic_time() + OAUTH_DIALOG_CLOSE_TIMEOUT;

	oauth_transaction_complete(transaction, AUTH_CANCELLED);
	g_mutex_lock(&transaction->mutex);
	if (!transaction->dialog && !transaction->dialog_pending) {
		g_mutex_unlock(&transaction->mutex);
		return;
	}
	g_mutex_unlock(&transaction->mutex);
	gdk_threads_add_idle_full(G_PRIORITY_DEFAULT_IDLE, oauth_transaction_close_idle,
				  oauth_transaction_ref(transaction), oauth_transaction_unref);
	g_mutex_lock(&transaction->mutex);
	while (!transaction->closed &&
	       g_cond_wait_until(&transaction->condition, &transaction->mutex, deadline)) {
	}
	gboolean closed = transaction->closed;
	g_mutex_unlock(&transaction->mutex);
	/*
	 * The idle still runs and destroys the window; the wait is bounded so a
	 * busy main loop cannot hold the worker. Say so, because until it runs
	 * the sign-in window stays on screen with nothing behind it.
	 */
	if (!closed)
		REMMINA_PLUGIN_WARNING("avd-oauth: sign-in window not closed within %d s",
				       (int)(OAUTH_DIALOG_CLOSE_TIMEOUT / G_TIME_SPAN_SECOND));
}

static gboolean oauth_query_value(const gchar *query, const gchar *name, gchar **value)
{
	*value = NULL;
	if (!query)
		return FALSE;
	gchar **parts = g_strsplit(query, "&", -1);
	for (gchar **part = parts; part && *part; part++) {
		gchar *separator = strchr(*part, '=');
		if (!separator)
			continue;
		gchar *key = g_uri_unescape_segment(*part, separator, NULL);
		if (g_strcmp0(key, name) == 0) {
			g_free(key);
			if (*value) {
				g_clear_pointer(value, g_free);
				g_strfreev(parts);
				return FALSE;
			}
			*value = g_uri_unescape_string(separator + 1, NULL);
			continue;
		}
		g_free(key);
	}
	g_strfreev(parts);
	return *value != NULL;
}

static gboolean oauth_callback_matches(RemminaOAuthTransaction *transaction, const gchar *uri)
{
	const gchar *expected_uri = transaction->expected_redirect;
	const gchar *expected_state = transaction->state;
	GUri *actual = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
	GUri *expected = expected_uri ? g_uri_parse(expected_uri, G_URI_FLAGS_NONE, NULL) : NULL;
	gchar *state = NULL;
	gchar *code = NULL;
	gchar *oauth_error = NULL;
	gboolean destination = actual && expected && g_uri_get_scheme(actual) &&
			       g_uri_get_scheme(expected) && g_uri_get_host(actual) && g_uri_get_host(expected) &&
			       g_ascii_strcasecmp(g_uri_get_scheme(actual), g_uri_get_scheme(expected)) == 0 &&
			       g_ascii_strcasecmp(g_uri_get_host(actual), g_uri_get_host(expected)) == 0 &&
			       g_uri_get_port(actual) == g_uri_get_port(expected) &&
			       g_strcmp0(g_uri_get_path(actual), g_uri_get_path(expected)) == 0 &&
			       g_uri_get_userinfo(actual) == NULL && g_uri_get_fragment(actual) == NULL;
	gboolean state_ok = destination && oauth_query_value(g_uri_get_query(actual), "state", &state) &&
			    g_strcmp0(state, expected_state) == 0;
	gboolean has_code = state_ok && oauth_query_value(g_uri_get_query(actual), "code", &code);
	gboolean has_error = state_ok && oauth_query_value(g_uri_get_query(actual), "error", &oauth_error);
	gboolean result = state_ok && (has_code != has_error);

	g_free(state);
	g_free(code);
	g_free(oauth_error);
	if (actual)
		g_uri_unref(actual);
	if (expected)
		g_uri_unref(expected);
	return result;
}

static gboolean oauth_pkce_new(gchar **state, gchar **verifier, gchar **challenge)
{
	guchar random_state[32];
	guchar random_verifier[32];

	if (winpr_RAND(random_state, sizeof(random_state)) != 0 ||
	    winpr_RAND(random_verifier, sizeof(random_verifier)) != 0)
		return FALSE;
	*state = crypto_base64url_encode(random_state, sizeof(random_state));
	*verifier = crypto_base64url_encode(random_verifier, sizeof(random_verifier));
	if (!*state || !*verifier)
		return FALSE;
	guint8 digest[32];
	gsize digest_length = sizeof(digest);
	GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(checksum, (const guchar *)*verifier, strlen(*verifier));
	g_checksum_get_digest(checksum, digest, &digest_length);
	g_checksum_free(checksum);
	*challenge = crypto_base64url_encode(digest, digest_length);
	return *challenge != NULL;
}

/*
 * The authority, tenant, client id, scope, and redirect format must form a
 * combination one supported cloud publishes. The redirect format is passed to
 * winpr_asprintf(), so restricting it to the table's literals also keeps
 * untrusted settings out of a format argument.
 */
static BOOL avd_oauth_settings_are_safe(const char *base, const char *tenantid,
					const char *client_id, const char *scope,
					const char *redirect_format)
{
	static const char avd_client_id[] = "a85cf173-4192-42f8-81fa-777a763e6e2c";
	const RemminaAvdCloud *cloud = remmina_avd_cloud_for_authority(base);

	if (!cloud || !tenantid || !client_id || !scope || !redirect_format)
		return FALSE;
	if (strcmp(client_id, avd_client_id) != 0 || strlen(tenantid) > 128)
		return FALSE;
	for (const char *current = tenantid; *current; current++)
		if (!g_ascii_isalnum(*current) && *current != '-' && *current != '.')
			return FALSE;
	if (strcmp(scope, cloud->scope) != 0)
		return FALSE;
	return strcmp(redirect_format, cloud->redirect_format) == 0 ||
	       strcmp(redirect_format, REMMINA_AVD_REDIRECT_DYNAMIC) == 0;
}

static char* extract_authorization_code(char* url)
{
	WINPR_ASSERT(url);

	for (char* p = strchr(url, '?'); p++ != NULL; p = strchr(p, '&'))
	{
		if (strncmp(p, "code=", 5) != 0)
			continue;

		char* end = NULL;
		p += 5;

		end = strchr(p, '&');
		if (end)
			*end = '\0';

		return p;
	}

	return NULL;
}

static gchar* get_auth_hints(RemminaProtocolWidget *gp) {
	RemminaFile *remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	GString *url_params = g_string_new(NULL);

	const gchar* username = remmina_plugin_service->file_get_string(remminafile, "username");
	if (username != NULL) {
		gchar* username_escaped = g_uri_escape_string(username, NULL, TRUE);
		g_string_append_printf(url_params, "&login_hint=%s", username_escaped);
		g_free(username_escaped);
	}

	const gchar* domain = remmina_plugin_service->file_get_string(remminafile, "domain");
	if (domain != NULL) {
		gchar* domain_escaped = g_uri_escape_string(domain, NULL, TRUE);
		g_string_append_printf(url_params, "&domain_hint=%s", domain_escaped);
		g_free(domain_escaped);
	}

	return g_string_free(url_params, FALSE);
}

static gboolean delete_event_cb(GtkWidget *dialog, GdkEvent *event, RemminaOAuthTransaction *transaction)
{
	oauth_transaction_complete(transaction, AUTH_CANCELLED);
	return FALSE;
}

static gboolean decide_policy_cb(WebKitWebView *web_view, WebKitPolicyDecision *decision,
				 WebKitPolicyDecisionType type, RemminaOAuthTransaction *transaction)
{
	WebKitNavigationPolicyDecision *nav_decision;

	switch (type) {
	case WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION:
			nav_decision = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
			WebKitNavigationAction *nav_action =
				webkit_navigation_policy_decision_get_navigation_action(nav_decision);

		if (webkit_navigation_action_is_redirect(nav_action)) {
			WebKitURIRequest *req = webkit_navigation_action_get_request(nav_action);
			const gchar *uri = webkit_uri_request_get_uri(req);
			if (oauth_callback_matches(transaction, uri)) {
				oauth_transaction_complete(transaction, uri);
				GtkWidget *dialog = gtk_widget_get_toplevel(GTK_WIDGET(web_view));
				gtk_widget_destroy(GTK_WIDGET(dialog));
			}
		}
		return FALSE;
	default:
		/* Making no decision results in webkit_policy_decision_use(). */
		return FALSE;
	}
	return TRUE;
}

static void remmina_rdp_webview_set_title(GtkWindow *dialog, RemminaProtocolWidget *gp) {
	RemminaFile *remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	const gchar* name = remmina_plugin_service->file_get_string(remminafile, "name");

	// TRANSLATORS: “%s” is a placeholder for the connection profile name
	gchar* title = g_strdup_printf(_("Authenticating to “%s”…"), (name ? name : "*"));
	gtk_window_set_title(dialog, title);

	g_free(title);
}

static gboolean remmina_rdp_webview_show(gpointer data)
{
	RemminaOAuthTransaction *transaction = data;
	const gchar *auth_uri = transaction->auth_uri;

	/* Claim the dialog slot atomically with the completion check. */
	g_mutex_lock(&transaction->mutex);
	if (transaction->completed) {
		g_mutex_unlock(&transaction->mutex);
		return G_SOURCE_REMOVE;
	}
	transaction->dialog_pending = TRUE;
	g_mutex_unlock(&transaction->mutex);

	GtkWidget *dialog = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	remmina_rdp_webview_set_title(GTK_WINDOW(dialog), transaction->gp);
	gtk_window_set_default_size(GTK_WINDOW(dialog), 500, 500);

	WebKitWebView *webView = WEBKIT_WEB_VIEW(webkit_web_view_new());
	gtk_container_add(GTK_CONTAINER(dialog), GTK_WIDGET(webView));
	GUri *authentication_uri = g_uri_parse(auth_uri, G_URI_FLAGS_NONE, NULL);
	const gchar *authentication_host = authentication_uri ? g_uri_get_host(authentication_uri) : NULL;
	if (!authentication_host || g_uri_get_scheme(authentication_uri) == NULL ||
	    g_ascii_strcasecmp(g_uri_get_scheme(authentication_uri), "https") != 0 ||
	    (transaction->is_avd && !remmina_avd_cloud_for_authority(authentication_host))) {
		REMMINA_PLUGIN_WARNING("avd-auth: refusing the sign-in window for a non-https or unrecognized authority");
		if (authentication_uri)
			g_uri_unref(authentication_uri);
		oauth_transaction_complete(transaction, AUTH_CANCELLED);
		gtk_widget_destroy(dialog);
		g_mutex_lock(&transaction->mutex);
		transaction->dialog_pending = FALSE;
		g_mutex_unlock(&transaction->mutex);
		return G_SOURCE_REMOVE;
	}
	g_object_set_data_full(G_OBJECT(webView), "rdp-authentication-host",
			       g_ascii_strdown(authentication_host, -1), g_free);
	g_uri_unref(authentication_uri);

	webkit_web_view_load_uri(webView, auth_uri);

	g_mutex_lock(&transaction->mutex);
	transaction->dialog = dialog;
	transaction->dialog_pending = FALSE;
	g_mutex_unlock(&transaction->mutex);
	g_signal_connect(dialog, "destroy", G_CALLBACK(oauth_dialog_destroy_cb),
			 oauth_transaction_ref(transaction));
	g_signal_connect(dialog, "delete-event", G_CALLBACK(delete_event_cb), transaction);
	g_signal_connect(webView, "decide-policy", G_CALLBACK(decide_policy_cb), transaction);
	g_signal_connect(webView, "authenticate", G_CALLBACK(remmina_rdp_webview_pkcs11_authenticate), dialog);

	gtk_widget_show_all(dialog);

	return G_SOURCE_REMOVE;
}

static BOOL remmina_rdp_get_rdsaad_access_token(freerdp* instance, const char* scope,
	const char* req_cnf, char** token)
{
	assert(instance);
	assert(instance->context);

	rfContext *rfi;
	RemminaProtocolWidget *gp;

	rfi = (rfContext *)instance->context;
	gp = rfi->protocol_widget;

	char* token_request = NULL;
	size_t token_request_len = 0;
	char* redirect_uri = NULL;
	size_t redirect_uri_len = 0;
	char* auth_uri = NULL;
	size_t auth_uri_len = 0;
	char *auth_hints = NULL;
	char *oauth_state = NULL;
	char *pkce_verifier = NULL;
	char *pkce_challenge = NULL;
	gchar *expected_redirect = NULL;
	RemminaOAuthTransaction *transaction = NULL;

	assert(scope);
	assert(req_cnf);
	assert(token);

	BOOL rc = FALSE;
	*token = NULL;

	const char* client_id =
	    freerdp_settings_get_string(instance->context->settings, FreeRDP_GatewayAvdClientID);
	if (!client_id) {
		goto cleanup;
	}

	winpr_asprintf(&redirect_uri, &redirect_uri_len,
	               "ms-appx-web%%3a%%2f%%2fMicrosoft.AAD.BrokerPlugin%%2f%s", client_id);
	if (!redirect_uri) {
		goto cleanup;
	}
	expected_redirect = g_uri_unescape_string(redirect_uri, NULL);
	if (!expected_redirect || !oauth_pkce_new(&oauth_state, &pkce_verifier, &pkce_challenge))
		goto cleanup;

	const char* ep = freerdp_utils_aad_get_wellknown_string(instance->context,
	                                                        AAD_WELLKNOWN_authorization_endpoint);
	if (!ep)
		goto cleanup;

	auth_hints = get_auth_hints(gp);
	if (!auth_hints) {
		goto cleanup;
	}

	winpr_asprintf(&auth_uri, &auth_uri_len, "%s?client_id=%s&response_type="
		       "code&scope=%s&redirect_uri=%s&state=%s&code_challenge=%s&code_challenge_method=S256%s",
		       ep, client_id, scope, redirect_uri, oauth_state, pkce_challenge, auth_hints);
	if (!auth_uri) {
		goto cleanup;
	}

	/* Fail closed if a previous transaction on this widget was never cleaned up. */
	if (g_object_get_data(G_OBJECT(gp), "oauth-transaction"))
		goto cleanup;
	transaction = oauth_transaction_new(gp, auth_uri, expected_redirect, oauth_state);
	g_object_set_data_full(G_OBJECT(gp), "oauth-transaction", oauth_transaction_ref(transaction),
			       oauth_transaction_unref);
	gdk_threads_add_idle_full(G_PRIORITY_DEFAULT_IDLE, remmina_rdp_webview_show,
				  oauth_transaction_ref(transaction), oauth_transaction_unref);

	char *token_uri = oauth_transaction_wait(transaction);
	if (token_uri) {
		if (g_str_equal(token_uri, AUTH_CANCELLED)) {
			rc = FALSE;
			g_free(token_uri);
			goto cleanup;
		}

		char* code = extract_authorization_code(token_uri);
		if (!code) {
			g_free(token_uri);
			goto cleanup;
		}

		if (winpr_asprintf(&token_request, &token_request_len,
				   "grant_type=authorization_code&code=%s&client_id=%s&scope=%s&redirect_uri=%"
				   "s&req_cnf=%s&code_verifier=%s",
				   code, client_id, scope, redirect_uri, req_cnf, pkce_verifier) <= 0) {
			g_free(token_uri);
			goto cleanup;
		}

		rc = client_common_get_access_token(instance, token_request, token);
		g_free(token_uri);
	}

cleanup:
	free(auth_uri);
	free(redirect_uri);
	free(token_request);
	free(auth_hints);
	free(oauth_state);
	free(pkce_verifier);
	free(pkce_challenge);
	g_free(expected_redirect);
	if (transaction) {
		oauth_transaction_close(transaction);
		g_object_set_data(G_OBJECT(gp), "oauth-transaction", NULL);
		oauth_transaction_unref(transaction);
	}
	return rc && (*token != NULL);
}

static BOOL remmina_rdp_get_avd_access_token(freerdp* instance, char** token) {
	assert(instance);
	assert(instance->context);

	rfContext *rfi;
	RemminaProtocolWidget *gp;

	rfi = (rfContext *)instance->context;
	gp = rfi->protocol_widget;

	char* token_request = NULL;
	size_t token_request_len = 0;
	char* redirect_uri = NULL;
	size_t redirect_uri_len = 0;
	char* auth_uri = NULL;
	size_t auth_uri_len = 0;
	char *auth_hints = NULL;
	char *oauth_state = NULL;
	char *pkce_verifier = NULL;
	char *pkce_challenge = NULL;
	gchar *expected_redirect = NULL;
	RemminaOAuthTransaction *transaction = NULL;
	const char *scope = freerdp_settings_get_string(instance->context->settings,
							FreeRDP_GatewayAvdScope);

	assert(token);

	BOOL rc = FALSE;
	*token = NULL;

	const char* client_id =
	    freerdp_settings_get_string(instance->context->settings, FreeRDP_GatewayAvdClientID);
	const char* base = freerdp_settings_get_string(instance->context->settings,
	                                               FreeRDP_GatewayAzureActiveDirectory);
	const BOOL useTenant =
	    freerdp_settings_get_bool(instance->context->settings, FreeRDP_GatewayAvdUseTenantid);
	const char* tenantid = "common";
	if (useTenant) {
		tenantid =
		    freerdp_settings_get_string(instance->context->settings, FreeRDP_GatewayAvdAadtenantid);
	}
	const char *redirect_format = freerdp_settings_get_string(
		instance->context->settings, FreeRDP_GatewayAvdAccessAadFormat);
	if (!avd_oauth_settings_are_safe(base, tenantid, client_id, scope, redirect_format)) {
		goto cleanup;
	}

	winpr_asprintf(&redirect_uri, &redirect_uri_len, redirect_format, base, tenantid);
	if (!redirect_uri) {
		goto cleanup;
	}
	expected_redirect = g_uri_unescape_string(redirect_uri, NULL);
	if (!expected_redirect || !oauth_pkce_new(&oauth_state, &pkce_verifier, &pkce_challenge))
		goto cleanup;

	const char* ep = freerdp_utils_aad_get_wellknown_string(instance->context,
	                                                        AAD_WELLKNOWN_authorization_endpoint);
	if (!ep)
		goto cleanup;

	auth_hints = get_auth_hints(gp);
	if (!auth_hints) {
		goto cleanup;
	}

	winpr_asprintf(&auth_uri, &auth_uri_len, "%s?client_id=%s&response_type="
		       "code&scope=%s&redirect_uri=%s&state=%s&code_challenge=%s&code_challenge_method=S256%s",
		       ep, client_id, scope, redirect_uri, oauth_state, pkce_challenge, auth_hints);
	if (!auth_uri) {
		goto cleanup;
	}

	/* Fail closed if a previous transaction on this widget was never cleaned up. */
	if (g_object_get_data(G_OBJECT(gp), "oauth-transaction"))
		goto cleanup;
	transaction = oauth_transaction_new(gp, auth_uri, expected_redirect, oauth_state);
	transaction->is_avd = TRUE;
	g_object_set_data_full(G_OBJECT(gp), "oauth-transaction", oauth_transaction_ref(transaction),
			       oauth_transaction_unref);
	gdk_threads_add_idle_full(G_PRIORITY_DEFAULT_IDLE, remmina_rdp_webview_show,
				  oauth_transaction_ref(transaction), oauth_transaction_unref);

	char *token_uri = oauth_transaction_wait(transaction);
	if (token_uri) {
		if (g_str_equal(token_uri, AUTH_CANCELLED))
		{
			rc = FALSE;
			g_free(token_uri);
			goto cleanup;
		}

		char* code = extract_authorization_code(token_uri);
		if (!code) {
			g_free(token_uri);
			goto cleanup;
		}

		if (winpr_asprintf(
			    &token_request, &token_request_len,
			    "grant_type=authorization_code&code=%s&client_id=%s&scope=%s&redirect_uri=%s&code_verifier=%s", code,
			    client_id, scope, redirect_uri, pkce_verifier) <= 0) {
			g_free(token_uri);
			goto cleanup;
		}

		rc = client_common_get_access_token(instance, token_request, token);
		g_free(token_uri);
	}

cleanup:
	free(auth_uri);
	free(redirect_uri);
	free(token_request);
	free(auth_hints);
	free(oauth_state);
	free(pkce_verifier);
	free(pkce_challenge);
	g_free(expected_redirect);
	if (transaction) {
		oauth_transaction_close(transaction);
		g_object_set_data(G_OBJECT(gp), "oauth-transaction", NULL);
		oauth_transaction_unref(transaction);
	}
	return rc && (*token != NULL);
}

BOOL remmina_rdp_get_access_token(freerdp* instance, AccessTokenType tokenType, char** token,
									size_t count, ...)
{
	const char* scope = NULL;
	const char* req_cnf = NULL;

	va_list ap = { 0 };
	va_start(ap, count);
	if (tokenType == ACCESS_TOKEN_TYPE_AAD)
	{
		if (count < 2)
		{
			REMMINA_PLUGIN_ERROR(
			         "ACCESS_TOKEN_TYPE_AAD expected 2 additional arguments, but got %zu, aborting",
			         count);
			va_end(ap);
			return FALSE;
		}
		else if (count > 2) {
			REMMINA_PLUGIN_WARNING(
			          "ACCESS_TOKEN_TYPE_AAD expected 2 additional arguments, but got %zu, ignoring",
			          count);
		}
		scope = va_arg(ap, const char*);
		req_cnf = va_arg(ap, const char*);
	}
	else if (tokenType == ACCESS_TOKEN_TYPE_AVD)
	{
		if (count != 0) {
			REMMINA_PLUGIN_WARNING(
			          "ACCESS_TOKEN_TYPE_AVD expected 0 additional arguments, but got %zu, ignoring",
			          count);
		}
	}
	va_end(ap);

#ifdef WITH_SSO_MIB
	if (remmina_sso_mib_try_access_token(instance, tokenType, token, count, scope, req_cnf))
		return TRUE;
#endif

	switch (tokenType)
	{
		case ACCESS_TOKEN_TYPE_AAD:
			return remmina_rdp_get_rdsaad_access_token(instance, scope, req_cnf, token);
		case ACCESS_TOKEN_TYPE_AVD:
			return remmina_rdp_get_avd_access_token(instance, token);
		default:
			REMMINA_PLUGIN_ERROR("Unexpected value for AccessTokenType [%" PRIuz "], aborting", tokenType);
			return FALSE;
	}
}
#else
#if FREERDP_VERSION_MAJOR >= 3
BOOL remmina_rdp_get_access_token(freerdp* instance, AccessTokenType tokenType, char** token,
                                    size_t count, ...)
{
#ifdef WITH_SSO_MIB
	const char* scope = NULL;
	const char* req_cnf = NULL;

	va_list ap = { 0 };
	va_start(ap, count);
	if (tokenType == ACCESS_TOKEN_TYPE_AAD && count >= 2)
	{
		scope = va_arg(ap, const char*);
		req_cnf = va_arg(ap, const char*);
	}
	va_end(ap);

	if (remmina_sso_mib_try_access_token(instance, tokenType, token, count, scope, req_cnf))
		return TRUE;
#endif
	return client_cli_get_access_token(instance, tokenType, token, count);
}
#endif
#endif
