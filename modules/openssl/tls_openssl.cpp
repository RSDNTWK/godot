/**************************************************************************/
/*  tls_openssl.cpp                                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "tls_openssl.h"

#include "crypto_openssl.h"

#include "core/config/project_settings.h"
#ifdef TOOLS_ENABLED
#include "editor/settings/editor_settings.h"
#endif

#include <openssl/err.h>
#include <openssl/x509v3.h>

namespace {
bool tls13_enabled() {
#ifdef TOOLS_ENABLED
	if (EditorSettings::get_singleton()) {
		return EditorSettings::get_singleton()->get_setting("network/tls/enable_tls_v1.3").operator bool();
	}
#endif
	return GLOBAL_GET("network/tls/enable_tls_v1.3").operator bool();
}
} // namespace

Error OpenSSLTLS::setup(const Ref<TLSOptions> &p_options, const String &p_hostname, bool p_server, bool p_datagram) {
	ERR_FAIL_COND_V(p_options.is_null() || p_options->is_server() != p_server, ERR_INVALID_PARAMETER);
	const PackedStringArray groups = p_options->get_post_quantum_groups();
	const bool strict = !groups.is_empty();
	ERR_FAIL_COND_V_MSG(strict && (p_datagram || !tls13_enabled()), ERR_UNAVAILABLE, "Post-quantum groups require TLS 1.3 over a stream.");

	ERR_clear_error();
	OpenSSLPtr<SSL_CTX, SSL_CTX_free> ctx(SSL_CTX_new(p_datagram ? DTLS_method() : TLS_method()));
	ERR_FAIL_COND_V(!ctx, FAILED);
	const int min_version = p_datagram ? DTLS1_2_VERSION : strict ? TLS1_3_VERSION
																  : TLS1_2_VERSION;
	const int max_version = p_datagram ? DTLS1_2_VERSION : tls13_enabled() ? TLS1_3_VERSION
																		   : TLS1_2_VERSION;
	ERR_FAIL_COND_V(SSL_CTX_set_min_proto_version(ctx.get(), min_version) != 1 || SSL_CTX_set_max_proto_version(ctx.get(), max_version) != 1, FAILED);
	SSL_CTX_set_options(ctx.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
	SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	if (strict) {
		const CharString allowed = String(":").join(groups).utf8();
		ERR_FAIL_COND_V_MSG(SSL_CTX_set1_groups_list(ctx.get(), allowed.get_data()) != 1, ERR_UNAVAILABLE, "The requested post-quantum TLS groups are unavailable in this build.");
		SSL_CTX_set_options(ctx.get(), SSL_OP_NO_TICKET);
		SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_OFF);
		ERR_FAIL_COND_V(SSL_CTX_set_num_tickets(ctx.get(), 0) != 1 || SSL_CTX_set_max_early_data(ctx.get(), 0) != 1, FAILED);
	}

	if (p_server) {
		Ref<CryptoKeyOpenSSL> key = p_options->get_private_key();
		Ref<X509CertificateOpenSSL> cert = p_options->get_own_certificate();
		ERR_FAIL_COND_V(key.is_null() || cert.is_null(), ERR_INVALID_PARAMETER);
		MutexLock key_lock(key->mutex);
		MutexLock certificate_lock(cert->mutex);
		const Vector<X509 *> &chain = cert->certs;
		ERR_FAIL_COND_V(!key->key || key->public_only || chain.is_empty(), ERR_INVALID_PARAMETER);
		ERR_FAIL_COND_V(SSL_CTX_use_certificate(ctx.get(), chain[0]) != 1 ||
						SSL_CTX_use_PrivateKey(ctx.get(), key->key) != 1 ||
						SSL_CTX_check_private_key(ctx.get()) != 1,
				ERR_INVALID_PARAMETER);
		for (int i = 1; i < chain.size(); i++) {
			ERR_FAIL_COND_V(SSL_CTX_add1_chain_cert(ctx.get(), chain[i]) != 1, ERR_INVALID_PARAMETER);
		}
	} else {
		const bool custom_trust = p_options->get_trusted_ca_chain().is_valid();
		if (!p_options->is_unsafe_client() || custom_trust) {
			Ref<X509CertificateOpenSSL> trusted = custom_trust ? Ref<X509CertificateOpenSSL>(p_options->get_trusted_ca_chain()) : CryptoOpenSSL::get_default_certificates();
			ERR_FAIL_COND_V(trusted.is_null(), ERR_UNCONFIGURED);
			MutexLock certificate_lock(trusted->mutex);
			ERR_FAIL_COND_V(trusted->certs.is_empty(), ERR_UNCONFIGURED);
			X509_STORE *store = SSL_CTX_get_cert_store(ctx.get());
			for (X509 *cert : trusted->certs) {
				ERR_clear_error();
				if (X509_STORE_add_cert(store, cert) != 1) {
					ERR_FAIL_COND_V(ERR_GET_REASON(ERR_peek_last_error()) != X509_R_CERT_ALREADY_IN_HASH_TABLE, FAILED);
					ERR_clear_error();
				}
			}
			if (custom_trust) {
				ERR_FAIL_COND_V(X509_STORE_set_flags(store, X509_V_FLAG_PARTIAL_CHAIN) != 1, FAILED);
			}
			SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
		}
	}

	OpenSSLPtr<SSL, SSL_free> ssl(SSL_new(ctx.get()));
	ERR_FAIL_COND_V(!ssl, FAILED);
	if (p_server) {
		SSL_set_accept_state(ssl.get());
	} else {
		SSL_set_connect_state(ssl.get());
		if (!p_options->is_unsafe_client()) {
			const String hostname = p_options->get_common_name_override().is_empty() ? p_hostname : p_options->get_common_name_override();
			ERR_FAIL_COND_V(hostname.is_empty() || hostname.contains_char(0), ERR_INVALID_PARAMETER);
			const CharString name = hostname.utf8();
			if (hostname.is_valid_ip_address()) {
				ERR_FAIL_COND_V(X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()), name.get_data()) != 1, FAILED);
			} else {
				SSL_set_hostflags(ssl.get(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
				ERR_FAIL_COND_V(SSL_set_tlsext_host_name(ssl.get(), name.get_data()) != 1 || SSL_set1_host(ssl.get(), name.get_data()) != 1, FAILED);
			}
		}
	}
	context = std::move(ctx);
	session = std::move(ssl);
	required_groups = groups;
	return OK;
}

bool OpenSSLTLS::negotiated_policy() const {
	if (required_groups.is_empty()) {
		return true;
	}
	const char *group = SSL_get0_group_name(session.get());
	if (SSL_version(session.get()) != TLS1_3_VERSION || !group || SSL_session_reused(session.get())) {
		return false;
	}
	for (const String &allowed : required_groups) {
		if (allowed.nocasecmp_to(group) == 0) {
			return true;
		}
	}
	return false;
}

void OpenSSLTLS::clear() {
	session.reset();
	context.reset();
	required_groups.clear();
}
