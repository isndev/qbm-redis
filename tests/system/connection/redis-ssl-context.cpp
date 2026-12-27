/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *         http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 *         limitations under the License.
 */

//
// System tier: the SECURE redis client (qb::redis::ssl::client, transport::stcp) now builds its TLS from a
// value-semantic qb::io::ssl::Context — carrying the verify mode plus an OPTIONAL private CA and client
// certificate (Redis::make_connect_socket_) — and hands the ready socket to the existing-socket connect()
// overload, instead of threading only a bare `verify_peer` bool through the connector.
//
// This file is the NEGATIVE-PROOF of that feature:
//   * it INSTANTIATES the secure client, which forces the stcp `make_connect_socket_()` Context path to
//     compile (previously no test instantiated the secure client at all);
//   * it exercises the NEW mTLS / custom-CA setters `set_ssl_root_cert()` + `set_ssl_client_certificate()`
//     which did not exist before — so under the pre-feature client this translation unit does not compile.
//
// End-to-end mTLS / private-CA validation against a live server is an integration concern (needs a redis
// configured with `tls-cert-file`/`tls-ca-cert-file`); the Context-building primitives it composes
// (Context::client().trust()/identity()/verify(), fail-closed on a bad path) are proven in qb-io's
// ssl-context-value / ssl-context-config suites.
//

#include <chrono>
#include <string>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#include <qb/io/async.h>
#include <qb/io/tcp/listener.h>
#include <qbm/redis/redis.h>

#ifdef QB_HAS_SSL
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#ifdef QB_HAS_SSL

// Instantiating the secure client here is the load-bearing compile check for the Context path.
TEST(RedisSslContext, SecureClientExposesTlsMaterialSetters) {
    qb::io::async::init();

    qb::redis::tcp::ssl::client client{qb::io::uri{"rediss://127.0.0.1:6380"}};

    // The verify toggle round-trips (feeds make_connect_socket_ -> Context::verify()).
    client.set_verify_peer(false);
    EXPECT_FALSE(client.verify_peer());
    client.set_verify_peer(true);
    EXPECT_TRUE(client.verify_peer());

    // The NEW capability: a private CA and a client certificate for mutual TLS. These setters simply not
    // existing is what makes this a negative-proof — the file would not build against the old client.
    client.set_ssl_root_cert("private-ca.pem");
    client.set_ssl_client_certificate("client.pem", "client.key");

    SUCCEED() << "secure redis client instantiated; custom-CA + client-certificate API compiled and callable";
}

// Drives an actual connect so Redis::make_connect_socket_() RUNS — it builds the ssl::Context from the
// options (verify mode + trust(root_cert) + identity(cert,key)) and hands the socket to the existing-socket
// connect() overload — rather than only compiling. Port 1 on loopback is refused, so the connect fails fast;
// the point is that the Context-building path is EXERCISED end-to-end and the client fails gracefully.
TEST(RedisSslContext, SecureClientBuildsContextSocketOnConnect) {
    qb::io::async::init();

    // verify_peer=false branch of make_connect_socket_: Context::verify(none) + trust(root_cert) + identity.
    qb::redis::tcp::ssl::client insecure{qb::io::uri{"tcp://127.0.0.1:1"}};
    insecure.set_verify_peer(false);
    insecure.set_ssl_root_cert("qb-nonexistent-private-ca.pem");                     // make_connect_socket_ -> Context::trust()
    insecure.set_ssl_client_certificate("qb-nonexistent.pem", "qb-nonexistent.key"); // -> Context::identity()
    EXPECT_FALSE(qb::io::async::run_sync(insecure.connect()))
        << "connect (verify off) must fail on a refused endpoint, having exercised make_connect_socket_()";

    // verify_peer=true branch (secure default): still builds the Context socket, still fails on the refused endpoint.
    qb::redis::tcp::ssl::client verifying{qb::io::uri{"tcp://127.0.0.1:1"}};
    verifying.set_verify_peer(true);
    EXPECT_FALSE(qb::io::async::run_sync(verifying.connect()))
        << "connect (verify on) must fail on a refused endpoint, having exercised make_connect_socket_()";
}

namespace redis_ssl_context_test {

/// A server's TLS context with a certificate no store holds: self-signed, made here. Falsy when OpenSSL refuses it.
qb::io::ssl::Context
self_signed_server() {
    EVP_PKEY  *key         = EVP_RSA_gen(2048);
    X509      *certificate = X509_new();
    X509_NAME *name        = X509_NAME_new();
    SSL_CTX   *ctx         = SSL_CTX_new(TLS_server_method());
    const bool made =
        key && certificate && name && ctx && ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1) == 1
        && X509_gmtime_adj(X509_getm_notBefore(certificate), -3600) != nullptr
        && X509_gmtime_adj(X509_getm_notAfter(certificate), 3600) != nullptr && X509_set_pubkey(certificate, key) == 1
        && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("127.0.0.1"), -1, -1, 0) == 1
        && X509_set_subject_name(certificate, name) == 1 && X509_set_issuer_name(certificate, name) == 1
        && X509_sign(certificate, key, EVP_sha256()) > 0 && SSL_CTX_use_certificate(ctx, certificate) == 1
        && SSL_CTX_use_PrivateKey(ctx, key) == 1;
    X509_NAME_free(name);
    X509_free(certificate);
    EVP_PKEY_free(key);
    if (made)
        return qb::io::ssl::Context::adopt(ctx);
    SSL_CTX_free(ctx);
    return {};
}

/// What one connect ended with: the handshake as the server saw it, and why the client says it failed.
struct seen {
    bool            accepted  = false;
    bool            completed = false;
    bool            connected = false;
    std::error_code why;
    std::string     words;
};

/// One connect of a secure client to a self-signed server that says nothing after its handshake.
seen
one_client(bool verifies) {
    seen                       out;
    qb::io::tcp::ssl::listener listener;
    listener.init(self_signed_server());
    if (listener.ssl_handle() == nullptr || listener.listen_v4(0, "127.0.0.1") != 0)
        return out;
    listener.set_nonblocking(true); // a client that never dials ends the wait below, and its case, with accepted false
    const auto  port = listener.local_endpoint().port();
    std::thread server([&] {
        const auto               hang = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        qb::io::tcp::ssl::socket session;
        while (!(out.accepted = listener.accept(session) == 0) && std::chrono::steady_clock::now() < hang)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        if (!out.accepted)
            return;
        session.set_nonblocking(true);
        while (!session.handshake_complete() && session.handshake_status() >= 0 && std::chrono::steady_clock::now() < hang)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        out.completed = session.handshake_complete();
        session.disconnect();
    });
    // The client outlives the server's thread: closed before, its reset may take from the server what it has not read yet.
    qb::redis::tcp::ssl::client client{qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)}};
    if (!verifies)
        client.set_verify_peer(false);
    auto connecting = client.connect();
    out.connected   = qb::io::async::run_sync(connecting);
    out.why         = connecting.error();
    out.words       = connecting.message();
    server.join();
    return out;
}

} // namespace redis_ssl_context_test

// A secure client verifies its server by default, and a server no store vouches for is refused for its certificate: the
// connect says so. One that fails proves nothing by itself -- it fails as well for a port nobody listens on, as in the case
// above. The client is asked, not the server: the alert it sends may be lost with the reset that follows it. The control:
// the same server, the verification given up, handshakes.
TEST(RedisSslContext, AClientThatVerifiesRefusesASelfSignedServerForItsCertificate) {
    qb::io::async::init();

    const auto refused = redis_ssl_context_test::one_client(true);
    ASSERT_TRUE(refused.accepted) << "no server certificate, or the client that verifies never dialed";
    EXPECT_FALSE(refused.connected) << "a client that verifies took a self-signed server";
    EXPECT_FALSE(refused.completed) << "the handshake of a self-signed server was completed";
    EXPECT_STREQ(refused.why.category().name(), qb::io::ssl::openssl_category().name()) << refused.words;
    EXPECT_EQ(ERR_GET_REASON(static_cast<unsigned long>(static_cast<unsigned int>(refused.why.value()))), SSL_R_CERTIFICATE_VERIFY_FAILED)
        << "ended for something else than the certificate: " << refused.words;

    const auto taken = redis_ssl_context_test::one_client(false);
    ASSERT_TRUE(taken.accepted) << "no server certificate, or the client that does not verify never dialed";
    EXPECT_TRUE(taken.completed) << "set_verify_peer(false) did not give the verification up: " << taken.words;
}

#endif // QB_HAS_SSL
