/**************************************************************************/
/*  dtls_openssl.h                                                        */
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

#pragma once

#include "tls_openssl.h"

#include "core/io/dtls_server.h"

class OpenSSLCookieSecret : public RefCounted {
	GDCLASS(OpenSSLCookieSecret, RefCounted);

	uint8_t secret[32] = {};

public:
	Error initialize();
	bool make_cookie(const Ref<PacketPeerUDP> &p_peer, unsigned char *r_cookie, unsigned int *r_length) const;
	~OpenSSLCookieSecret() override;
};

class PacketPeerOpenSSL : public PacketPeerDTLS {
	GDSOFTCLASS(PacketPeerOpenSSL, PacketPeerDTLS);

	Ref<PacketPeerUDP> peer;
	Ref<OpenSSLCookieSecret> cookie_secret;
	OpenSSLTLS tls;
	Status status = STATUS_DISCONNECTED;
	unsigned int mtu = 1200;
	uint8_t decrypted[SSL3_RT_MAX_PLAIN_LENGTH];

	static int _bio_read(BIO *p_bio, char *r_data, int p_length);
	static int _bio_write(BIO *p_bio, const char *p_data, int p_length);
	static long _bio_control(BIO *p_bio, int p_command, long p_value, void *p_data);
	static int _generate_cookie(SSL *p_ssl, unsigned char *r_data, unsigned int *r_length);
	static int _verify_cookie(SSL *p_ssl, const unsigned char *p_data, unsigned int p_length);
	Error _start(Ref<PacketPeerUDP> p_peer, const String &p_hostname, Ref<TLSOptions> p_options, Ref<OpenSSLCookieSecret> p_secret);
	Error _handshake();
	Error _io_error(int p_result);
	void _close(Status p_status);

public:
	static void initialize();
	static void finalize() {
		_create = nullptr;
		available = false;
	}
	Error connect_to_peer(Ref<PacketPeerUDP> p_base, const String &p_hostname, Ref<TLSOptions> p_options) override;
	Error accept_peer(Ref<PacketPeerUDP> p_peer, Ref<TLSOptions> p_options, Ref<OpenSSLCookieSecret> p_secret);
	void poll() override;
	void disconnect_from_peer() override;
	Status get_status() const override { return status; }
	Error get_packet(const uint8_t **r_buffer, int &r_bytes) override;
	Error put_packet(const uint8_t *p_buffer, int p_bytes) override;
	int get_available_packet_count() const override;
	int get_max_packet_size() const override { return 488; }
	~PacketPeerOpenSSL() override { disconnect_from_peer(); }
};

class DTLSServerOpenSSL : public DTLSServer {
	GDSOFTCLASS(DTLSServerOpenSSL, DTLSServer);

	Ref<TLSOptions> options;
	Ref<OpenSSLCookieSecret> secret;

public:
	static void initialize();
	static void finalize() {
		_create = nullptr;
		available = false;
	}
	Error setup(Ref<TLSOptions> p_options) override;
	void stop() override;
	Ref<PacketPeerDTLS> take_connection(Ref<PacketPeerUDP> p_peer) override;
};
