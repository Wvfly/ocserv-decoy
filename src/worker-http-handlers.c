/*
 * Copyright (C) 2013-2018 Nikos Mavrogiannopoulos
 * Copyright (C) 2015 Red Hat
 *
 * This file is part of ocserv.
 *
 * ocserv is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * ocserv is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <gnutls/gnutls.h>
#include <gnutls/crypto.h>
#include <gnutls/x509.h>
#include <errno.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <time.h>

#include <vpn.h>
#include <worker.h>
#include <tlslib.h>

/*
 * Decoy ("camouflage") responses: make the plain-HTTP face of the server look
 * like an ordinary web server instead of ocserv.  Configured with the
 * 'decoy-server-header' and 'decoy-page' options.
 */
#define DECOY_DEFAULT_SERVER "nginx"

#define DECOY_DEFAULT_PAGE                                                \
	"<!DOCTYPE html>\n<html>\n<head>\n<title>Welcome</title>\n"       \
	"<style>html{color-scheme:light dark;}body{width:35em;margin:0 auto;" \
	"font-family:Tahoma,Verdana,Arial,sans-serif;}</style>\n"         \
	"</head>\n<body>\n<h1>Welcome</h1>\n"                             \
	"<p>The site is under construction. Please check back later.</p>\n" \
	"</body>\n</html>\n"

static const char *decoy_server(worker_st *ws)
{
	const char *s = WSCONFIG(ws)->decoy_server_header;

	return (s != NULL && s[0] != 0) ? s : DECOY_DEFAULT_SERVER;
}

/* Emits "Server:" and "Date:" like a regular web server would, optionally
 * followed by the administrator-configured included-http-headers. */
static int send_common_headers(worker_st *ws, int cfg_headers)
{
	static const char *const wd[] = { "Sun", "Mon", "Tue", "Wed",
					  "Thu", "Fri", "Sat" };
	static const char *const mo[] = { "Jan", "Feb", "Mar", "Apr",
					  "May", "Jun", "Jul", "Aug",
					  "Sep", "Oct", "Nov", "Dec" };
	time_t now = time(NULL);
	struct tm tm;

	if (cstp_printf(ws, "Server: %s\r\n", decoy_server(ws)) < 0)
		return -1;

	if (gmtime_r(&now, &tm) != NULL &&
	    cstp_printf(ws, "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n",
			wd[tm.tm_wday % 7], tm.tm_mday, mo[tm.tm_mon % 12],
			tm.tm_year + 1900, tm.tm_hour, tm.tm_min,
			tm.tm_sec) < 0)
		return -1;

	/* the headers set with included-http-headers: always on error pages,
	 * on the decoy page only if 'decoy-http-headers' is set */
	if (cfg_headers && add_owasp_headers(ws) < 0)
		return -1;
	return 0;
}

/* nginx-style error page. @realm is only used for 401 responses. */
static int send_error_page(worker_st *ws, unsigned http_ver,
			   const char *status_line, const char *title,
			   const char *realm)
{
	char body[512];
	int len;

	len = snprintf(body, sizeof(body),
		       "<html>\r\n<head><title>%s</title></head>\r\n"
		       "<body>\r\n<center><h1>%s</h1></center>\r\n"
		       "<hr><center>%.128s</center>\r\n</body>\r\n</html>\r\n",
		       title, title, decoy_server(ws));
	if (len < 0 || (size_t)len >= sizeof(body))
		return -1;

	if (cstp_printf(ws, "HTTP/1.%u %s\r\n", http_ver, status_line) < 0 ||
	    send_common_headers(ws, 1) < 0 ||
	    cstp_puts(ws, "Content-Type: text/html\r\n") < 0 ||
	    (realm != NULL &&
	     cstp_printf(ws, "WWW-Authenticate: Basic realm=\"%s\"\r\n",
			 realm) < 0) ||
	    cstp_printf(ws, "Content-Length: %u\r\n", (unsigned)len) < 0 ||
	    cstp_puts(ws, "Connection: close\r\n\r\n") < 0 ||
	    cstp_send(ws, body, len) < 0)
		return -1;
	return 0;
}

int response_404(worker_st *ws, unsigned http_ver)
{
	return send_error_page(ws, http_ver, "404 Not Found", "404 Not Found",
			       NULL);
}

int response_401(worker_st *ws, unsigned http_ver, char *realm)
{
	return send_error_page(ws, http_ver, "401 Unauthorized",
			       "401 Authorization Required", realm);
}

/* Client-controlled text must not be able to forge log lines: keep only
 * printable ASCII and truncate. */
static void sanitize_for_log(char *dst, size_t dstlen, const char *src)
{
	size_t i;

	for (i = 0; i + 1 < dstlen && src[i] != 0; i++) {
		unsigned char c = (unsigned char)src[i];
		dst[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
	}
	dst[i] = 0;
}

/* Logs (at info level) a request from a non-VPN client; the client IP is
 * part of the log prefix. @action is "page" or "404" for GET requests that
 * were answered with the decoy page / a 404, and "pass" for POST requests,
 * which are processed normally (the body is never logged: it may carry
 * credentials). */
void log_decoy_request(worker_st *ws, const char *method, const char *action)
{
	char url[161], ua[65];

	sanitize_for_log(url, sizeof(url), ws->req.url);
	sanitize_for_log(ua, sizeof(ua), ws->req.user_agent);
	oclog(ws, LOG_INFO, "decoy %s: %s '%s' UA '%s'", action, method, url,
	      ua);
}

int response_500(worker_st *ws, unsigned http_ver)
{
	return send_error_page(ws, http_ver, "500 Internal Server Error",
			       "500 Internal Server Error", NULL);
}

/* POST URLs a VPN client really uses: the first request goes to "/" and the
 * login form is submitted to "/auth". The URLs of the features the
 * administrator enabled explicitly stay reachable: /svc, the kkdcp URLs and,
 * with select-group-by-url, /<group> for the configured groups. */
int decoy_post_allowed(worker_st *ws, const char *url)
{
	size_t n = strcspn(url, "?");
	unsigned int i;

	if ((n == 1 && url[0] == '/') || (n == 5 && strncmp(url, "/auth", 5) == 0))
		return 1;

	if (n == 4 && strncmp(url, "/svc", 4) == 0 &&
	    WSCONFIG(ws)->cisco_svc_client_compat)
		return 1;

	/* with select-group-by-url the client POSTs to /<group>: only the
	 * groups listed with select-group are accepted */
	if (WSCONFIG(ws)->select_group_by_url && n > 1 && url[0] == '/') {
		const char *dg = WSCONFIG(ws)->default_select_group;

		for (i = 0; i < WSCONFIG(ws)->group_list_size; i++) {
			if (strlen(WSCONFIG(ws)->group_list[i]) == n - 1 &&
			    strncmp(url + 1, WSCONFIG(ws)->group_list[i], n - 1) == 0)
				return 1;
		}
		if (dg != NULL && strlen(dg) == n - 1 &&
		    strncmp(url + 1, dg, n - 1) == 0)
			return 1;
	}

	for (i = 0; i < WSCONFIG(ws)->kkdcp_size; i++) {
		if (WSCONFIG(ws)->kkdcp[i].url != NULL &&
		    strcmp(WSCONFIG(ws)->kkdcp[i].url, url) == 0)
			return 1;
	}

	return 0;
}

/* Check the optional exact-match User-Agent whitelist.
 *
 * Returns 1 (allowed) when the whitelist is disabled -- the caller then
 * applies the legacy decoy policy -- or when the request's complete UA
 * string is byte-for-byte equal (case sensitive, strcmp) to one of the
 * configured 'decoy-ua-allow' entries. Returns 0 otherwise.
 *
 * The match uses ws->req.user_agent_full, not the 64-byte truncated
 * ws->req.user_agent field, so long UAs are compared in full. */
int decoy_ua_whitelist_allows(worker_st *ws)
{
	const struct cfg_st *cfg = WSCONFIG(ws);
	unsigned int i;

	if (!cfg->decoy_ua_whitelist)
		return 1;

	if (ws->req.user_agent_full == NULL)
		return 0;

	for (i = 0; i < cfg->decoy_ua_allow_size; i++) {
		if (cfg->decoy_ua_allow[i] != NULL &&
		    strcmp(ws->req.user_agent_full, cfg->decoy_ua_allow[i]) == 0)
			return 1;
	}

	return 0;
}

/* Page shown to anything that is not a recognised VPN client (browsers,
 * scanners, curl...). Serves the file set by 'decoy-page' if it can be read,
 * otherwise a built-in placeholder. No ocserv-specific headers or cookies
 * are sent. */
int get_decoy_handler(worker_st *ws, unsigned http_ver)
{
	const char *path = WSCONFIG(ws)->decoy_page;
	struct stat st;
	int ret;

	cstp_cork(ws);
	if (path != NULL && path[0] != 0) {
		if (stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
		    st.st_size > 0 && st.st_size < (16 * 1024 * 1024)) {
			if (cstp_printf(ws, "HTTP/1.%u 200 OK\r\n", http_ver) <
				    0 ||
			    send_common_headers(ws, WSCONFIG(ws)->decoy_http_headers) < 0 ||
			    cstp_puts(ws, "Content-Type: text/html\r\n") < 0 ||
			    cstp_printf(ws, "Content-Length: %u\r\n",
					(unsigned)st.st_size) < 0 ||
			    cstp_puts(ws, "Connection: keep-alive\r\n\r\n") <
				    0 ||
			    cstp_uncork(ws) < 0)
				return -1;
			ret = cstp_send_file(ws, path);
			return (ret < 0) ? -1 : 0;
		}
		oclog(ws, LOG_INFO,
		      "cannot use decoy-page '%s'; serving the built-in page",
		      path);
	}

	if (cstp_printf(ws, "HTTP/1.%u 200 OK\r\n", http_ver) < 0 ||
	    send_common_headers(ws, WSCONFIG(ws)->decoy_http_headers) < 0 ||
	    cstp_puts(ws, "Content-Type: text/html\r\n") < 0 ||
	    cstp_printf(ws, "Content-Length: %u\r\n",
			(unsigned)(sizeof(DECOY_DEFAULT_PAGE) - 1)) < 0 ||
	    cstp_puts(ws, "Connection: keep-alive\r\n\r\n") < 0 ||
	    cstp_send(ws, DECOY_DEFAULT_PAGE, sizeof(DECOY_DEFAULT_PAGE) - 1) <
		    0 ||
	    cstp_uncork(ws) < 0)
		return -1;
	return 0;
}

static int send_headers(worker_st *ws, unsigned http_ver, const char *content_type,
			unsigned content_length)
{
	if (cstp_printf(ws, "HTTP/1.%u 200 OK\r\n", http_ver) < 0 ||
	    cstp_puts  (ws, "Connection: Keep-Alive\r\n") < 0 ||
	    cstp_printf(ws, "Content-Type: %s\r\n", content_type) < 0 ||
	    cstp_puts  (ws, "X-Transcend-Version: 1\r\n") < 0 ||
	    cstp_printf(ws, "Content-Length: %u\r\n", content_length) < 0 ||
		add_owasp_headers(ws) < 0 ||
	    cstp_puts  (ws, "\r\n") < 0)
		return -1;
	return 0;
}

static int send_data(worker_st *ws, unsigned http_ver, const char *content_type,
		       const char *data, int content_length)
{
	/* don't bother uncorking on error - the connection will be closed anyway */
	cstp_cork(ws);
	if (send_headers(ws, http_ver, content_type, content_length) < 0 ||
	    cstp_send(ws, data, content_length) < 0 ||
	    cstp_uncork(ws) < 0)
		return -1;
	return 0;
}

int get_cert_handler(worker_st * ws, unsigned http_ver)
{
	if (ws->conn_type != SOCK_TYPE_UNIX) { /* we have TLS */
		const gnutls_datum_t *certs;
		gnutls_datum_t out = {NULL, 0};
		int ret;

		oclog(ws, LOG_DEBUG, "requested server certificate");

		certs = gnutls_certificate_get_ours(ws->session);
		if (certs == NULL) {
			return -1;
		}

		ret = gnutls_pem_base64_encode_alloc("CERTIFICATE", &certs[0], &out);
		if (ret < 0)
			return -1;

		ret = send_data(ws, http_ver, "application/x-pem-file", (char*)out.data, out.size);
		gnutls_free(out.data);

		return ret;
	} else {
		return -1;
	}
}
int get_cert_der_handler(worker_st * ws, unsigned http_ver)
{
	if (ws->conn_type != SOCK_TYPE_UNIX) { /* we have TLS */
		const gnutls_datum_t *certs;

		oclog(ws, LOG_DEBUG, "requested raw server certificate");

		certs = gnutls_certificate_get_ours(ws->session);
		if (certs == NULL) {
			return -1;
		}

		return send_data(ws, http_ver, "application/pkix-cert", (char*)certs[0].data, certs[0].size);
	} else {
		return -1;
	}
}


static
int ca_handler(worker_st * ws, unsigned http_ver, unsigned der)
{
	if (ws->conn_type != SOCK_TYPE_UNIX) { /* we have TLS */
		const gnutls_datum_t *certs;
		gnutls_datum_t out = {NULL, 0}, tmpca;
		unsigned i;
		int ret;
		gnutls_x509_crt_t issuer = NULL, crt = NULL;

		oclog(ws, LOG_DEBUG, "requested server CA");

		certs = gnutls_certificate_get_ours(ws->session);
		if (certs == NULL) {
			oclog(ws, LOG_DEBUG, "could not obtain our cert");
			return -1;
		}

		ret = gnutls_x509_crt_init(&crt);
		if (ret < 0) {
			oclog(ws, LOG_DEBUG, "could not initialize cert");
			return -1;
		}

		ret = gnutls_x509_crt_init(&issuer);
		if (ret < 0) {
			oclog(ws, LOG_DEBUG, "could not initialize cert");
			ret = -1;
			goto cleanup;
		}

		ret = gnutls_x509_crt_import(crt, &certs[0], GNUTLS_X509_FMT_DER);
		if (ret < 0) {
			ret = -1;
			oclog(ws, LOG_DEBUG, "could not import our cert");
			goto cleanup;
		}

		for (i=0;i<8;i++) {
			ret = gnutls_certificate_get_crt_raw(WSCREDS(ws)->xcred, i, 1, &tmpca);
			if (ret < 0) {
				goto cleanup;
			}

			ret = gnutls_x509_crt_import(issuer, &tmpca, GNUTLS_X509_FMT_DER);
			if (ret < 0) {
				ret = -1;
				oclog(ws, LOG_DEBUG, "could not import issuer cert");
				goto cleanup;
			}

			ret = gnutls_x509_crt_check_issuer(crt, issuer);
			if (ret != 0) {
				ret = gnutls_x509_crt_export2(issuer, der?GNUTLS_X509_FMT_DER:GNUTLS_X509_FMT_PEM, &out);
				if (ret < 0) {
					ret = -1;
					oclog(ws, LOG_DEBUG, "could not export issuer of cert");
					goto cleanup;
				}
				break;
			}

			gnutls_x509_crt_deinit(issuer);
			issuer = NULL;
		}

		ret = send_data(ws, http_ver, "application/pkix-cert", (char*)out.data, out.size);

 cleanup:
		if (ret == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE) {
			oclog(ws, LOG_DEBUG, "could not get CA; does the server cert list contain the CA certificate?");
			ret = -1;
		}

		if (crt)
			gnutls_x509_crt_deinit(crt);
		if (issuer)
			gnutls_x509_crt_deinit(issuer);
		gnutls_free(out.data);

		return ret;
	} else {
		return -1;
	}
}

int get_ca_handler(worker_st * ws, unsigned http_ver)
{
	return ca_handler(ws, http_ver, 0);
}

int get_ca_der_handler(worker_st * ws, unsigned http_ver)
{
	return ca_handler(ws, http_ver, 1);
}

#ifdef ANYCONNECT_CLIENT_COMPAT
int get_config_handler(worker_st *ws, unsigned http_ver)
{
	int ret;
	struct stat st;

	oclog(ws, LOG_HTTP_DEBUG, "requested config: %s", ws->req.url);

	cookie_authenticate_or_exit(ws);

	if (ws->user_config->xml_config_file == NULL) {
		oclog(ws, LOG_INFO, "requested config but no config file is set");
		response_404(ws, http_ver);
		return -1;
	}

	ret = stat(ws->user_config->xml_config_file, &st);
	if (ret == -1) {
		oclog(ws, LOG_INFO, "cannot load config file '%s'", ws->user_config->xml_config_file);
		response_404(ws, http_ver);
		return -1;
	}

	cstp_cork(ws);
	if (send_headers(ws, http_ver, "text/xml", (unsigned)st.st_size) < 0 ||
	    cstp_uncork(ws) < 0)
		return -1;

	ret = cstp_send_file(ws, ws->user_config->xml_config_file);
	if (ret < 0) {
		oclog(ws, LOG_ERR, "error sending file '%s': %s", ws->user_config->xml_config_file, gnutls_strerror(ret));
		return -1;
	}

	return 0;
}

#define VPN_VERSION "0,0,0000\n"
#define XML_START "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<vpn rev=\"1.0\">\n</vpn>\n"

int get_string_handler(worker_st *ws, unsigned http_ver)
{
	oclog(ws, LOG_HTTP_DEBUG, "requested fixed string: %s", ws->req.url);
	if (!strcmp(ws->req.url, "/1/binaries/update.txt")) {
		return send_data(ws, http_ver, "text/xml", VPN_VERSION,
				   sizeof(VPN_VERSION) - 1);
	} else {
		return send_data(ws, http_ver, "text/xml", XML_START,
				   sizeof(XML_START) - 1);
	}
}

#define SH_SCRIPT "#!/bin/sh\n\n" \
	"exit 0"

int get_dl_handler(worker_st *ws, unsigned http_ver)
{
	oclog(ws, LOG_HTTP_DEBUG, "requested downloader: %s", ws->req.url);
	return send_data(ws, http_ver, "application/x-shellscript", SH_SCRIPT,
			   sizeof(SH_SCRIPT) - 1);
}

#define EMPTY_MSG "<html></html>\n"

int get_empty_handler(worker_st *ws, unsigned http_ver)
{
	return send_data(ws, http_ver, "text/html", EMPTY_MSG,
			   sizeof(EMPTY_MSG) - 1);
}

#endif
