/**************************************************************************/
/*  dtls_openssl.cpp                                                      */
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

#include "dtls_openssl.h"

#include "core/object/class_db.h"
#include "core/os/os.h"

#include <openssl/err.h>

#include <cstring>

Error OpenSSLCookieSecret::initialize() {
	return OS::get_singleton()->get_entropy(secret, sizeof(secret));
}

bool OpenSSLCookieSecret::make_cookie(const Ref<PacketPeerUDP> &p_peer, unsigned char *r_cookie, unsigned int *r_length) const {
	const IPAddress address = p_peer->get_packet_address();
	const int port = p_peer->get_packet_port();
	if (!address.is_valid() || port <= 0 || port > 65535) {
		return false;
	}
	uint8_t endpoint[18];
	memcpy(endpoint, address.get_ipv6(), 16);
	endpoint[16] = port >> 8;
	endpoint[17] = port & 0xff;
	size_t length = 0;
	if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, secret, sizeof(secret), endpoint, sizeof(endpoint), r_cookie, 32, &length) || length != 32) {
		return false;
	}
	*r_length = length;
	return true;
}

OpenSSLCookieSecret::~OpenSSLCookieSecret() {
	OPENSSL_cleanse(secret, sizeof(secret));
}

void PacketPeerOpenSSL::initialize() {
	_create = [](bool p_notify) -> PacketPeerDTLS * { return static_cast<PacketPeerDTLS *>(ClassDB::creator<PacketPeerOpenSSL>(p_notify)); };
	available = true;
}

void DTLSServerOpenSSL::initialize() {
	_create = [](bool p_notify) -> DTLSServer * { return static_cast<DTLSServer *>(ClassDB::creator<DTLSServerOpenSSL>(p_notify)); };
	available = true;
}

int PacketPeerOpenSSL::_bio_read(BIO *p_bio, char *r_data, int p_length) {
	BIO_clear_retry_flags(p_bio);
	if (p_length <= 0) {
		return 0;
	}
	PacketPeerOpenSSL *self = static_cast<PacketPeerOpenSSL *>(BIO_get_data(p_bio));
	const int queued = self->peer->get_available_packet_count();
	if (queued < 0) {
		return -1;
	}
	if (!queued) {
		BIO_set_retry_read(p_bio);
		return -1;
	}
	const uint8_t *data = nullptr;
	int size = 0;
	if (self->peer->get_packet(&data, size) != OK) {
		return -1;
	}
	if (size <= 0 || size > p_length) {
		// A datagram cannot be split across BIO reads.
		BIO_set_retry_read(p_bio);
		return -1;
	}
	memcpy(r_data, data, size);
	return size;
}

int PacketPeerOpenSSL::_bio_write(BIO *p_bio, const char *p_data, int p_length) {
	BIO_clear_retry_flags(p_bio);
	if (p_length <= 0) {
		return 0;
	}
	PacketPeerOpenSSL *self = static_cast<PacketPeerOpenSSL *>(BIO_get_data(p_bio));
	const Error error = self->peer->put_packet(reinterpret_cast<const uint8_t *>(p_data), p_length);
	if (error == OK) {
		return p_length;
	}
	if (error == ERR_BUSY) {
		BIO_set_retry_write(p_bio);
	}
	return -1;
}

long PacketPeerOpenSSL::_bio_control(BIO *p_bio, int p_command, long p_value, void *) {
	PacketPeerOpenSSL *self = static_cast<PacketPeerOpenSSL *>(BIO_get_data(p_bio));
	switch (p_command) {
		case BIO_CTRL_FLUSH:
		case BIO_CTRL_DGRAM_SET_NEXT_TIMEOUT:
			return 1;
		case BIO_CTRL_DGRAM_GET_MTU:
		case BIO_CTRL_DGRAM_QUERY_MTU:
		case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
			return self->mtu;
		case BIO_CTRL_DGRAM_SET_MTU:
			if (p_value <= 0 || p_value > 65535) {
				return 0;
			}
			self->mtu = p_value;
			return p_value;
		case BIO_CTRL_DGRAM_GET_MTU_OVERHEAD:
			// Use the IPv6 IP/UDP overhead for both address families.
			return 48;
		default:
			return 0;
	}
}

int PacketPeerOpenSSL::_generate_cookie(SSL *p_ssl, unsigned char *r_data, unsigned int *r_length) {
	auto *self = static_cast<PacketPeerOpenSSL *>(SSL_get_app_data(p_ssl));
	return self && self->cookie_secret.is_valid() && self->cookie_secret->make_cookie(self->peer, r_data, r_length);
}

int PacketPeerOpenSSL::_verify_cookie(SSL *p_ssl, const unsigned char *p_data, unsigned int p_length) {
	unsigned char expected[32];
	unsigned int length = 0;
	return _generate_cookie(p_ssl, expected, &length) && length == p_length && CRYPTO_memcmp(expected, p_data, length) == 0;
}

Error PacketPeerOpenSSL::_start(Ref<PacketPeerUDP> p_peer, const String &p_hostname, Ref<TLSOptions> p_options, Ref<OpenSSLCookieSecret> p_secret) {
	ERR_FAIL_COND_V(p_peer.is_null() || !p_peer->is_socket_connected(), ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(status == STATUS_CONNECTED || status == STATUS_HANDSHAKING, ERR_ALREADY_IN_USE);
	const bool server = p_secret.is_valid();
	const Error error = tls.setup(p_options, p_hostname, server, true);
	if (error != OK) {
		return error;
	}

	static const OpenSSLPtr<BIO_METHOD, BIO_meth_free> method = [] {
		OpenSSLPtr<BIO_METHOD, BIO_meth_free> result(BIO_meth_new(BIO_TYPE_DGRAM, "Godot PacketPeerUDP"));
		if (!result || BIO_meth_set_read(result.get(), _bio_read) != 1 || BIO_meth_set_write(result.get(), _bio_write) != 1 ||
				BIO_meth_set_ctrl(result.get(), _bio_control) != 1) {
			result.reset();
		}
		return result;
	}();
	BIO *bio = method ? BIO_new(method.get()) : nullptr;
	if (!bio) {
		_close(STATUS_ERROR);
		return FAILED;
	}
	peer = p_peer;
	peer->set_blocking_mode(false);
	cookie_secret = p_secret;
	BIO_set_data(bio, this);
	BIO_set_init(bio, 1);
	SSL_set_bio(tls.get(), bio, bio);
	SSL_set_app_data(tls.get(), this);
	SSL_set_options(tls.get(), SSL_OP_NO_QUERY_MTU);
	SSL_set_mtu(tls.get(), mtu);
	if (server) {
		SSL_CTX_set_cookie_generate_cb(tls.get_context(), _generate_cookie);
		SSL_CTX_set_cookie_verify_cb(tls.get_context(), _verify_cookie);
		SSL_set_options(tls.get(), SSL_OP_COOKIE_EXCHANGE);
	}
	status = STATUS_HANDSHAKING;
	return _handshake();
}

Error PacketPeerOpenSSL::connect_to_peer(Ref<PacketPeerUDP> p_base, const String &p_hostname, Ref<TLSOptions> p_options) {
	return _start(p_base, p_hostname, p_options.is_valid() ? p_options : TLSOptions::client(), Ref<OpenSSLCookieSecret>());
}

Error PacketPeerOpenSSL::accept_peer(Ref<PacketPeerUDP> p_peer, Ref<TLSOptions> p_options, Ref<OpenSSLCookieSecret> p_secret) {
	ERR_FAIL_COND_V(p_secret.is_null(), ERR_INVALID_PARAMETER);
	return _start(p_peer, String(), p_options, p_secret);
}

Error PacketPeerOpenSSL::_handshake() {
	ERR_clear_error();
	if (DTLSv1_handle_timeout(tls.get()) < 0) {
		_close(STATUS_ERROR);
		return ERR_CONNECTION_ERROR;
	}
	const int result = SSL_do_handshake(tls.get());
	if (result == 1) {
		status = STATUS_CONNECTED;
		return OK;
	}
	const Error error = _io_error(result);
	return error == ERR_BUSY ? OK : error;
}

Error PacketPeerOpenSSL::_io_error(int p_result) {
	const int error = SSL_get_error(tls.get(), p_result);
	if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
		return ERR_BUSY;
	}
	if (error == SSL_ERROR_ZERO_RETURN) {
		_close(STATUS_DISCONNECTED);
		return ERR_FILE_EOF;
	}
	const long verify = SSL_get_verify_result(tls.get());
	_close(verify == X509_V_ERR_HOSTNAME_MISMATCH || verify == X509_V_ERR_IP_ADDRESS_MISMATCH ? STATUS_ERROR_HOSTNAME_MISMATCH : STATUS_ERROR);
	return ERR_CONNECTION_ERROR;
}

void PacketPeerOpenSSL::_close(Status p_status) {
	tls.clear();
	peer.unref();
	cookie_secret.unref();
	status = p_status;
}

void PacketPeerOpenSSL::poll() {
	if (status == STATUS_HANDSHAKING) {
		_handshake();
	} else if (status == STATUS_CONNECTED) {
		uint8_t byte = 0;
		ERR_clear_error();
		const int result = SSL_peek(tls.get(), &byte, 1);
		if (result <= 0) {
			_io_error(result);
		}
	}
}

void PacketPeerOpenSSL::disconnect_from_peer() {
	if (status == STATUS_CONNECTED) {
		ERR_clear_error();
		SSL_shutdown(tls.get());
	}
	_close(STATUS_DISCONNECTED);
}

Error PacketPeerOpenSSL::get_packet(const uint8_t **r_buffer, int &r_bytes) {
	*r_buffer = nullptr;
	r_bytes = 0;
	ERR_FAIL_COND_V(status != STATUS_CONNECTED, ERR_UNCONFIGURED);
	ERR_clear_error();
	const int result = SSL_read(tls.get(), decrypted, sizeof(decrypted));
	if (result <= 0) {
		return _io_error(result);
	}
	*r_buffer = decrypted;
	r_bytes = result;
	return OK;
}

Error PacketPeerOpenSSL::put_packet(const uint8_t *p_buffer, int p_bytes) {
	ERR_FAIL_COND_V(status != STATUS_CONNECTED, ERR_UNCONFIGURED);
	ERR_FAIL_COND_V(p_bytes < 0, ERR_INVALID_PARAMETER);
	if (p_bytes == 0) {
		return OK;
	}
	ERR_clear_error();
	const int result = SSL_write(tls.get(), p_buffer, p_bytes);
	return result == p_bytes ? OK : _io_error(result);
}

int PacketPeerOpenSSL::get_available_packet_count() const {
	return status == STATUS_CONNECTED && SSL_pending(tls.get()) > 0 ? 1 : 0;
}

Error DTLSServerOpenSSL::setup(Ref<TLSOptions> p_options) {
	ERR_FAIL_COND_V(p_options.is_null() || !p_options->is_server(), ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(secret.is_valid(), ERR_ALREADY_IN_USE);
	ERR_FAIL_COND_V(!p_options->get_post_quantum_groups().is_empty(), ERR_UNAVAILABLE);
	Ref<OpenSSLCookieSecret> candidate;
	candidate.instantiate();
	const Error error = candidate->initialize();
	if (error != OK) {
		return error;
	}
	options = p_options;
	secret = candidate;
	return OK;
}

void DTLSServerOpenSSL::stop() {
	options.unref();
	secret.unref();
}

Ref<PacketPeerDTLS> DTLSServerOpenSSL::take_connection(Ref<PacketPeerUDP> p_peer) {
	ERR_FAIL_COND_V(options.is_null() || p_peer.is_null(), Ref<PacketPeerDTLS>());
	Ref<PacketPeerOpenSSL> result;
	result.instantiate();
	ERR_FAIL_COND_V(result->accept_peer(p_peer, options, secret) != OK, Ref<PacketPeerDTLS>());
	return result;
}
