/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gp_http.h"

static int tcp_connect(const char *host, const char *port)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	struct addrinfo *it;
	int fd = -1;
	int rc;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	rc = getaddrinfo(host, port, &hints, &res);
	if (rc != 0)
		return -EHOSTUNREACH;

	for (it = res; it != NULL; it = it->ai_next) {
		fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC,
			    it->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, it->ai_addr, it->ai_addrlen) == 0)
			break;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	return fd < 0 ? -ECONNREFUSED : fd;
}

static int parse_url(const char *url, bool *https, char *host, size_t host_cap,
		     char *port, size_t port_cap, char *path, size_t path_cap)
{
	const char *p;
	const char *slash;
	const char *colon;

	if (!url)
		return -EINVAL;
	if (strncmp(url, "https://", 8) == 0) {
		*https = true;
		p = url + 8;
	} else if (strncmp(url, "http://", 7) == 0) {
		*https = false;
		p = url + 7;
	} else {
		return -EINVAL;
	}

	slash = strchr(p, '/');
	if (!slash)
		slash = p + strlen(p);
	colon = memchr(p, ':', (size_t)(slash - p));
	if (colon) {
		size_t hlen = (size_t)(colon - p);
		size_t plen = (size_t)(slash - colon - 1);

		if (hlen == 0 || hlen >= host_cap || plen == 0 ||
		    plen >= port_cap)
			return -EINVAL;
		memcpy(host, p, hlen);
		host[hlen] = '\0';
		memcpy(port, colon + 1, plen);
		port[plen] = '\0';
	} else {
		size_t hlen = (size_t)(slash - p);

		if (hlen == 0 || hlen >= host_cap)
			return -EINVAL;
		memcpy(host, p, hlen);
		host[hlen] = '\0';
		snprintf(port, port_cap, "%s", *https ? "443" : "80");
	}
	if (*slash == '\0')
		snprintf(path, path_cap, "/");
	else
		snprintf(path, path_cap, "%s", slash);
	return 0;
}

static int sock_write_all(int fd, SSL *ssl, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n;

		if (ssl)
			n = SSL_write(ssl, buf + off, (int)(len - off));
		else
			n = write(fd, buf + off, len - off);
		if (n <= 0)
			return -EIO;
		off += (size_t)n;
	}
	return 0;
}

static int sock_read(int fd, SSL *ssl, char *buf, size_t cap)
{
	if (ssl)
		return SSL_read(ssl, buf, (int)cap);
	return (int)read(fd, buf, cap);
}

int gp_http_get(const char *url, const char *token, const char *ca_file,
		char *body, size_t body_cap, size_t *body_len_out)
{
	bool https = false;
	char host[256];
	char port[16];
	char path[512];
	char req[8192];
	char *resp = NULL;
	size_t resp_len = 0;
	size_t resp_cap = 65536;
	int fd = -1;
	SSL_CTX *ssl_ctx = NULL;
	SSL *ssl = NULL;
	int status = -EIO;
	char *hdr_end;
	int n;

	if (body_len_out)
		*body_len_out = 0;
	if (parse_url(url, &https, host, sizeof(host), port, sizeof(port),
		      path, sizeof(path)) < 0)
		return -EINVAL;

	fd = tcp_connect(host, port);
	if (fd < 0)
		return fd;

	if (https) {
		ssl_ctx = SSL_CTX_new(TLS_client_method());
		if (!ssl_ctx)
			goto out;
		if (ca_file && ca_file[0]) {
			if (SSL_CTX_load_verify_locations(ssl_ctx, ca_file,
							  NULL) != 1)
				goto out;
			SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_PEER, NULL);
		} else {
			SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_NONE, NULL);
		}
		ssl = SSL_new(ssl_ctx);
		if (!ssl)
			goto out;
		SSL_set_fd(ssl, fd);
		SSL_set_tlsext_host_name(ssl, host);
		if (SSL_connect(ssl) != 1)
			goto out;
	}

	n = snprintf(req, sizeof(req),
		     "GET %s HTTP/1.1\r\n"
		     "Host: %s\r\n"
		     "Accept: application/json\r\n"
		     "Connection: close\r\n"
		     "%s%s%s"
		     "\r\n",
		     path, host,
		     token ? "Authorization: Bearer " : "",
		     token ? token : "",
		     token ? "\r\n" : "");
	if (n < 0 || (size_t)n >= sizeof(req))
		goto out;
	if (sock_write_all(fd, ssl, req, (size_t)n) < 0)
		goto out;

	resp = malloc(resp_cap);
	if (!resp) {
		status = -ENOMEM;
		goto out;
	}

	for (;;) {
		int r;

		if (resp_len + 2048 > resp_cap) {
			char *grown;
			size_t ncap = resp_cap * 2U;

			if (ncap > 2U * 1024U * 1024U)
				break;
			grown = realloc(resp, ncap);
			if (!grown)
				break;
			resp = grown;
			resp_cap = ncap;
		}
		r = sock_read(fd, ssl, resp + resp_len, resp_cap - resp_len - 1);
		if (r <= 0)
			break;
		resp_len += (size_t)r;
	}
	resp[resp_len] = '\0';

	if (resp_len < 12 || strncmp(resp, "HTTP/1.", 7) != 0)
		goto out;
	status = atoi(resp + 9);
	hdr_end = strstr(resp, "\r\n\r\n");
	if (!hdr_end)
		goto out;
	{
		bool chunked = false;
		char *te = strstr(resp, "Transfer-Encoding:");

		if (!te)
			te = strstr(resp, "transfer-encoding:");
		if (te && te < hdr_end && strstr(te, "chunked"))
			chunked = true;
		hdr_end += 4;
		if (body && body_cap > 0) {
			if (chunked) {
				const char *p = hdr_end;
				size_t out_len = 0;

				while (*p) {
					unsigned long chunk = strtoul(p, NULL, 16);
					const char *nl = strstr(p, "\r\n");

					if (!nl)
						break;
					p = nl + 2;
					if (chunk == 0)
						break;
					if (out_len + chunk >= body_cap)
						chunk = body_cap - 1 - out_len;
					memcpy(body + out_len, p, chunk);
					out_len += chunk;
					p += chunk;
					if (p[0] == '\r' && p[1] == '\n')
						p += 2;
				}
				body[out_len] = '\0';
				if (body_len_out)
					*body_len_out = out_len;
			} else {
				size_t blen = resp_len - (size_t)(hdr_end - resp);

				if (blen >= body_cap)
					blen = body_cap - 1;
				memcpy(body, hdr_end, blen);
				body[blen] = '\0';
				if (body_len_out)
					*body_len_out = blen;
			}
		}
	}

out:
	if (ssl) {
		SSL_shutdown(ssl);
		SSL_free(ssl);
	}
	if (ssl_ctx)
		SSL_CTX_free(ssl_ctx);
	if (fd >= 0)
		close(fd);
	free(resp);
	return status;
}
