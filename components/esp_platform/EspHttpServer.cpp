// SPDX-FileCopyrightText: 2026 Jon Irons <jon@irons.ws>
// SPDX-License-Identifier: MIT

#include "esp_platform/EspHttpServer.hpp"

#include "esp_platform/EspHttpRequest.hpp"
#include "esp_platform/EspHttpResponse.hpp"
#include "http/HttpHandler.hpp"
#include "logger/Logger.hpp"
#include "esp_err.h"
#include "esp_https_server.h"

#include <arpa/inet.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace esp_platform {

static httpd_method_t toEspIdfMethod(http::HttpMethod method) {
    switch (method) {
        case http::HttpMethod::Get:     return HTTP_GET;
        case http::HttpMethod::Post:    return HTTP_POST;
        case http::HttpMethod::Put:     return HTTP_PUT;
        case http::HttpMethod::Delete:  return HTTP_DELETE;
        case http::HttpMethod::Patch:   return HTTP_PATCH;
        case http::HttpMethod::Head:    return HTTP_HEAD;
        case http::HttpMethod::Options: return HTTP_OPTIONS;
    }
    return HTTP_GET;
}

static logger::Logger log{EspHttpServer::TAG};

// Must match conf.httpd.max_open_sockets in start() — kept as one constant so
// activeSocketCount()'s client_fds buffer always matches the real budget.
static constexpr int kMaxOpenSockets = 13;

// Embedded self-signed cert + key (see components/esp_platform/certs/ and CMakeLists.txt EMBED_TXTFILES)
extern const uint8_t servercert_pem_start[] asm("_binary_servercert_pem_start");
extern const uint8_t servercert_pem_end[]   asm("_binary_servercert_pem_end");
extern const uint8_t prvtkey_pem_start[]    asm("_binary_prvtkey_pem_start");
extern const uint8_t prvtkey_pem_end[]      asm("_binary_prvtkey_pem_end");

EspHttpServer::EspHttpServer()
    : server_(nullptr), redirectServer_(nullptr) {}

EspHttpServer::~EspHttpServer() {
    stop();
}

void EspHttpServer::setCert(std::string certPem, std::string keyPem) {
    runtimeCertPem_ = std::move(certPem);
    runtimeKeyPem_  = std::move(keyPem);
}

void EspHttpServer::setOnRequestCallback(std::function<void()> cb) {
    onRequest_ = std::move(cb);
}

void EspHttpServer::start() {
    if (server_) {
        return;
    }

    // ESP-IDF v6.0.3+ (incl. 6.1): HTTPD_SSL_CONFIG_DEFAULT() doesn't initialize the newly
    // added use_secure_element field — upstream macro bug, not ours.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    httpd_ssl_config_t conf = HTTPD_SSL_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    conf.httpd.uri_match_fn     = httpd_uri_match_wildcard;
    conf.httpd.lru_purge_enable = true;
    conf.httpd.global_user_ctx  = this;  // lets handlerAdapter() reach onRequest_
    // Diagnostic — logs peer IP:port on every accepted socket, before TLS
    // negotiation starts. See logPeerOnOpen()'s doc comment (declaration).
    conf.httpd.open_fn          = &EspHttpServer::logPeerOnOpen;
    // Pin to core 0 (with WiFi/LWIP). Core 1 is reserved for AudioStore's flush
    // task, whose blocking multi-second fwrite() calls were landing on the same
    // core as unaffined httpd instances, starving the watchdog mid-handshake
    // and causing TLS-RESET (esp_tls -0x7280) — confirmed by timestamp
    // correlation 2026-06-18.
    conf.httpd.core_id          = 0;
    // Socket budget (must satisfy: HTTPS + redirect + reserve <=
    // CONFIG_LWIP_MAX_SOCKETS). This is a device-wide budget, not just this
    // server's — a downstream app may run its own additional httpd_handle_t
    // instance(s) outside this repo (e.g. a dedicated plain-HTTP endpoint
    // kept off the HTTPS server) and any such sockets draw from the same
    // CONFIG_LWIP_MAX_SOCKETS pool. The reserve line below exists to cover
    // that alongside OTA/mDNS — if you're adding an app-level httpd
    // instance, check actual remaining headroom against the app's own
    // socket usage rather than assuming this reserve is untouched.
    //   HTTPS server:          13  (parallel ES-module fetches at page load)
    //   Redirect server:        4  (instantaneous redirects, low concurrency)
    //   OTA/mDNS/app reserve:   7  (shared headroom — OTA client, mDNS, and
    //                               any app-level httpd instance(s))
    //   Total:                 24  == CONFIG_LWIP_MAX_SOCKETS
    conf.httpd.max_open_sockets = kMaxOpenSockets;

    // Session resumption — tried 2026-07-14, REVERTED same day: setting
    // conf.session_tickets = true made esp_tls_cfg_server_session_tickets_init()
    // return ESP_ERR_NOT_SUPPORTED on real hardware, which makes
    // httpd_ssl_start() fail outright — and start() below returns on that
    // failure *before* reaching startRedirectServer(), so the failure took
    // down port 80 as well as 443, leaving only the app-level
    // AudioPullServer (8080) reachable. CONFIG_MBEDTLS_SERVER_SSL_SESSION_TICKETS
    // being enabled in sdkconfig is not sufficient on its own — something
    // else session tickets need (likely MBEDTLS_SSL_TICKET_C / the ticket
    // subsystem's own config, not yet identified) isn't satisfied by this
    // build. Do not re-enable without figuring out the actual prerequisite
    // first, and see the separate start()-early-return issue this exposed:
    // any httpd_ssl_start() failure currently kills the redirect server too,
    // which is arguably wrong regardless of what causes the failure.

    if (!runtimeCertPem_.empty()) {
        // Use the per-device cert generated/loaded by DeviceCert
        conf.servercert     = reinterpret_cast<const uint8_t *>(runtimeCertPem_.c_str());
        conf.servercert_len = runtimeCertPem_.size() + 1;  // include null terminator
        conf.prvtkey_pem    = reinterpret_cast<const uint8_t *>(runtimeKeyPem_.c_str());
        conf.prvtkey_len    = runtimeKeyPem_.size() + 1;
        log.info("Using runtime (per-device) TLS cert");
    } else {
        // Fall back to the embedded dev cert (EMBED_TXTFILES)
        conf.servercert     = servercert_pem_start;
        conf.servercert_len = servercert_pem_end - servercert_pem_start;
        conf.prvtkey_pem    = prvtkey_pem_start;
        conf.prvtkey_len    = prvtkey_pem_end - prvtkey_pem_start;
        log.warn("Using embedded fallback TLS cert — call setCert() for per-device certs");
    }

    esp_err_t err = httpd_ssl_start(&server_, &conf);
    if (err != ESP_OK) {
        log.error("httpd_ssl_start failed: %s", esp_err_to_name(err));
        server_ = nullptr;
        return;
    }
    log.info("HTTPS server started on port %d", conf.port_secure);

    startRedirectServer();
}

int EspHttpServer::activeSocketCount() const {
    if (!server_) {
        return -1;
    }
    size_t fds = kMaxOpenSockets;
    int client_fds[kMaxOpenSockets];
    esp_err_t err = httpd_get_client_list(server_, &fds, client_fds);
    if (err != ESP_OK) {
        log.warn("activeSocketCount: httpd_get_client_list failed: %s", esp_err_to_name(err));
        return -1;
    }
    return static_cast<int>(fds);
}

void EspHttpServer::stop() {
    if (server_) {
        httpd_ssl_stop(server_);
        server_ = nullptr;
    }
    stopRedirectServer();
}

void EspHttpServer::startRedirectServer() {
    if (redirectServer_) {
        return;
    }
    httpd_config_t cfg    = HTTPD_DEFAULT_CONFIG();
    cfg.server_port       = 80;
    cfg.ctrl_port         = 32767;          // must differ from the HTTPS server's ctrl_port
    cfg.uri_match_fn      = httpd_uri_match_wildcard;
    cfg.lru_purge_enable  = true;
    cfg.max_uri_handlers  = 8;
    cfg.max_open_sockets  = 4;              // redirects are instantaneous; see socket budget above

    esp_err_t err = httpd_start(&redirectServer_, &cfg);
    if (err != ESP_OK) {
        log.error("HTTP redirect httpd_start failed: %s", esp_err_to_name(err));
        redirectServer_ = nullptr;
        return;
    }

    static const httpd_method_t methods[] = {
        HTTP_GET, HTTP_POST, HTTP_PUT, HTTP_DELETE, HTTP_HEAD, HTTP_PATCH, HTTP_OPTIONS
    };
    for (auto method : methods) {
        httpd_uri_t uri = {
            .uri      = "/*",
            .method   = method,
            .handler  = &EspHttpServer::redirectHandler,
            .user_ctx = nullptr,
        };
        httpd_register_uri_handler(redirectServer_, &uri);
    }
    log.info("HTTP->HTTPS redirector started on port %d", cfg.server_port);
}

void EspHttpServer::stopRedirectServer() {
    if (redirectServer_) {
        httpd_stop(redirectServer_);
        redirectServer_ = nullptr;
    }
}

esp_err_t EspHttpServer::redirectHandler(httpd_req_t *req) {
    char host[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        host[0] = '\0';
    } else {
        // Strip any :port suffix so we land on the HTTPS default port (443).
        char *colon = strchr(host, ':');
        if (colon) {
            *colon = '\0';
        }
    }

    std::string location = "https://";
    location += host;
    location += req->uri;

    log.debug("redirect '%s' -> '%s'", req->uri, location.c_str());

    httpd_resp_set_status(req, "301 Moved Permanently");
    httpd_resp_set_hdr(req, "Location", location.c_str());
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Redirecting to HTTPS\n", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

void EspHttpServer::addRoutes(const std::string &path, http::HttpHandler *handler) {
    addGetRoute(path, handler);
    addPostRoute(path, handler);
    addDeleteRoute(path, handler);
}

void EspHttpServer::addGetRoute(const std::string &path, http::HttpHandler *handler) {
    addRoute(http::HttpMethod::Get, path, handler);
}

void EspHttpServer::addPostRoute(const std::string &path, http::HttpHandler *handler) {
    addRoute(http::HttpMethod::Post, path, handler);
}

void EspHttpServer::addDeleteRoute(const std::string &path, http::HttpHandler *handler) {
    addRoute(http::HttpMethod::Delete, path, handler);
}

void EspHttpServer::addRoute(http::HttpMethod method, const std::string &path,
                             http::HttpHandler *handler) {
    log.debug("addRoute %s '%s'", http::toString(method).c_str(), path.c_str());

    ownedPaths_.push_back(path);
    httpd_uri_t uri = {
        .uri      = ownedPaths_.back().c_str(),
        .method   = toEspIdfMethod(method),
        .handler  = &EspHttpServer::handlerAdapter,
        .user_ctx = handler
    };
    httpd_register_uri_handler(server_, &uri);
}

esp_err_t EspHttpServer::logPeerOnOpen(httpd_handle_t hd, int sockfd) {
    (void)hd;
    struct sockaddr_storage addr {};
    socklen_t addrLen = sizeof(addr);
    if (getpeername(sockfd, reinterpret_cast<struct sockaddr *>(&addr), &addrLen) != 0) {
        log.warn("session open — sockfd=%d, getpeername failed (errno=%d)", sockfd, errno);
        return ESP_OK;
    }

    char ipStr[INET6_ADDRSTRLEN] = {0};
    uint16_t port = 0;
    if (addr.ss_family == AF_INET) {
        auto *addr4 = reinterpret_cast<struct sockaddr_in *>(&addr);
        inet_ntop(AF_INET, &addr4->sin_addr, ipStr, sizeof(ipStr));
        port = ntohs(addr4->sin_port);
    } else if (addr.ss_family == AF_INET6) {
        auto *addr6 = reinterpret_cast<struct sockaddr_in6 *>(&addr);
        inet_ntop(AF_INET6, &addr6->sin6_addr, ipStr, sizeof(ipStr));
        port = ntohs(addr6->sin6_port);
    } else {
        snprintf(ipStr, sizeof(ipStr), "?");
    }

    log.info("session open — peer=%s:%u sockfd=%d", ipStr, port, sockfd);
    return ESP_OK;  // never reject the connection based on this hook
}

esp_err_t EspHttpServer::handlerAdapter(httpd_req_t *req) {
    log.debug("handlerAdapter '%s'", req->uri);
    auto *self = static_cast<EspHttpServer *>(httpd_get_global_user_ctx(req->handle));
    if (self && self->onRequest_) {
        self->onRequest_();
    }
    auto *handler = static_cast<http::HttpHandler *>(req->user_ctx);
    EspHttpRequest  request(req);
    EspHttpResponse response(req);
    common::Result handlerResp = handler->handle(request, response);
    if (common::Result::Ok != handlerResp) {
        log.error("handlerAdapter fail '%s'", req->uri);
    }
    return ESP_OK;
}

} // namespace esp_platform
