/* Just HTTP/HTTPS library. Build as a plugin or link it into your host.
 * Define JUST_NO_TLS for plain HTTP without mbedTLS.
 * WARNING: HTTPS does NOT verify server certificates (see docs/libraries.md). */
#include "just_http.h"

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <wincrypt.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #define SOCKET int
    #define INVALID_SOCKET (-1)
    #define closesocket close
#endif

#ifndef JUST_NO_TLS
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#endif

#if defined(_WIN32) && !defined(JUST_NO_TLS)
#include <wincrypt.h>

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    HCRYPTPROV hProv;
    (void)data;
    
    if (!CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        return -1;
    }
    
    if (!CryptGenRandom(hProv, (DWORD)len, output)) {
        CryptReleaseContext(hProv, 0);
        return -1;
    }
    
    CryptReleaseContext(hProv, 0);
    *olen = len;
    return 0;
}
#endif

static char* copy_string(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char*)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static char* net_send_recv(const char *host, int port, bool use_tls, const char *request, size_t request_len) {
#ifndef JUST_NO_TLS
    if (use_tls) {
        mbedtls_net_context server_fd;
        mbedtls_entropy_context entropy;
        mbedtls_ctr_drbg_context ctr_drbg;
        mbedtls_ssl_context ssl;
        mbedtls_ssl_config conf;
        char port_str[16];
        char *result = NULL;
        snprintf(port_str, sizeof(port_str), "%d", port);

        mbedtls_net_init(&server_fd);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_ctr_drbg_init(&ctr_drbg);
        mbedtls_entropy_init(&entropy);

        const char *pers = "just_https_client";
        int ret;
        if (mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
                                   (const unsigned char*)pers, strlen(pers)) != 0) goto tls_cleanup;
        if (mbedtls_net_connect(&server_fd, host, port_str, MBEDTLS_NET_PROTO_TCP) != 0) goto tls_cleanup;
        if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) goto tls_cleanup;

        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &ctr_drbg);
        if (mbedtls_ssl_setup(&ssl, &conf) != 0) goto tls_cleanup;
        mbedtls_ssl_set_hostname(&ssl, host);
        mbedtls_ssl_set_bio(&ssl, &server_fd, mbedtls_net_send, mbedtls_net_recv, NULL);

        while ((ret = mbedtls_ssl_handshake(&ssl)) != 0) {
            if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) goto tls_cleanup;
        }

        size_t written = 0;
        while (written < request_len) {
            ret = mbedtls_ssl_write(&ssl, (const unsigned char*)request + written, request_len - written);
            if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (ret < 0) goto tls_cleanup;
            written += (size_t)ret;
        }

        {
            size_t cap = MAX_STRING, total = 0;
            char *buf = malloc(cap);
            for (;;) {
                if (total + 4096 > cap) { cap *= 2; buf = realloc(buf, cap); }
                ret = mbedtls_ssl_read(&ssl, (unsigned char*)buf + total, cap - total - 1);
                if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
                if (ret <= 0) break;
                total += (size_t)ret;
            }
            buf[total] = '\0';
            result = buf;
        }
        mbedtls_ssl_close_notify(&ssl);

    tls_cleanup:
        mbedtls_net_free(&server_fd);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
        return result;
    }
#else
    if (use_tls) return NULL; 
#endif

    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET) return NULL;
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    struct hostent *he = gethostbyname(host);
    if (!he) { closesocket(sock); return NULL; }
    memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) { closesocket(sock); return NULL; }
    send(sock, request, (int)request_len, 0);

    size_t cap = MAX_STRING, total = 0;
    char *buf = malloc(cap);
    int n;
    while ((n = recv(sock, buf + total, (int)(cap - total - 1), 0)) > 0) {
        total += (size_t)n;
        if (total + 4096 > cap) { cap *= 2; buf = realloc(buf, cap); }
    }
    buf[total] = '\0';
    closesocket(sock);
    return buf;
}

static void parse_url(const char *url_in, char *host, size_t host_cap,
                       char *path, size_t path_cap, int *port, bool *use_tls) {
    char *url = copy_string(url_in);
    *use_tls = false;
    *port = 80;
    strncpy(path, "/", path_cap);

    char *p = url;
    char *scheme_end = strstr(url, "://");
    if (scheme_end) {
        if (strncmp(url, "https", 5) == 0) { *use_tls = true; *port = 443; }
        p = scheme_end + 3;
    }
    char *ps = strchr(p, '/');
    if (ps) {
        strncpy(path, ps, path_cap - 1);
        path[path_cap - 1] = '\0';
        *ps = '\0';
    }
    char *pp = strchr(p, ':');
    if (pp) {
        *pp = '\0';
        *port = atoi(pp + 1);
    }
    strncpy(host, p, host_cap - 1);
    host[host_cap - 1] = '\0';
    free(url);
}

static Value* http_get(JustState *j, Value **args, int count) {
    if (!just_has_capability(j, JUST_CAP_NET)) { just_error(j, "Network access disabled for this interpreter"); return just_null(); }
    if (count < 1 || args[0]->type != TYPE_STRING) return just_string("");
    char host[256], path[1024];
    int port; bool use_tls;
    parse_url(args[0]->data.string, host, sizeof(host), path, sizeof(path), &port, &use_tls);

    char req[2048];
    int req_len = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Just/2.0\r\nConnection: close\r\n\r\n", path, host);
    if (req_len < 0 || req_len >= (int)sizeof(req)) { just_error(j, "http_get: URL is too long"); return just_null(); }

    char *buf = net_send_recv(host, port, use_tls, req, (size_t)req_len);
    if (!buf) {
#ifndef JUST_NO_TLS
        return just_string("");
#else
        if (use_tls) { just_error(j, "HTTPS requested but this build has JUST_NO_TLS -- rebuild with mbedTLS to use https:// URLs"); }
        return just_string("");
#endif
    }
    char *body = strstr(buf, "\r\n\r\n");
    Value *result = body ? just_string(body + 4) : just_string(buf);
    free(buf);
    return result;
}

static Value* http_post(JustState *j, Value **args, int count) {
    if (!just_has_capability(j, JUST_CAP_NET)) { just_error(j, "Network access disabled for this interpreter"); return just_null(); }
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return just_string("");
    char *body = args[1]->data.string;
    char host[256], path[1024];
    int port; bool use_tls;
    parse_url(args[0]->data.string, host, sizeof(host), path, sizeof(path), &port, &use_tls);

    char *req = malloc(4096 + strlen(body));
    int req_len = sprintf(req, "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Just/2.0\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
             path, host, (int)strlen(body), body);

    char *buf = net_send_recv(host, port, use_tls, req, (size_t)req_len);
    free(req);
    if (!buf) {
#ifdef JUST_NO_TLS
        if (use_tls) { just_error(j, "HTTPS requested but this build has JUST_NO_TLS -- rebuild with mbedTLS to use https:// URLs"); }
#endif
        return just_string("");
    }
    char *resp = strstr(buf, "\r\n\r\n");
    Value *result = resp ? just_string(resp + 4) : just_string(buf);
    free(buf);
    return result;
}

#ifdef _WIN32
static void http_cleanup(void *data) { (void)data; WSACleanup(); }
#endif

void just_http_register(JustState *j) {
#ifdef _WIN32
    if (!just_get_lib_data(j, "http")) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) just_set_lib_data(j, "http", j, http_cleanup);
    }
#endif
    just_register_function(j, "http_get", http_get);
    just_register_function(j, "http_post", http_post);
}

#ifdef JUST_BUILD_PLUGIN
JUST_PLUGIN_EXPORT int just_plugin_init(JustState *j) {
    just_http_register(j);
    return JUST_PLUGIN_ABI;
}
#endif
