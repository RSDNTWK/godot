/**************************************************************************/
/*  stream_peer_openssl.h                                                 */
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

#include "core/io/stream_peer_tls.h"

class StreamPeerOpenSSL : public StreamPeerTLS {
	GDSOFTCLASS(StreamPeerOpenSSL, StreamPeerTLS);

	Ref<StreamPeer> base;
	OpenSSLTLS tls;
	Status status = STATUS_DISCONNECTED;
	int pending_write_size = 0;

	static int _bio_read(BIO *p_bio, char *r_output, int p_size);
	static int _bio_write(BIO *p_bio, const char *p_input, int p_size);
	static long _bio_control(BIO *p_bio, int p_command, long p_value, void *p_data);
	Error _start(Ref<StreamPeer> p_base, const String &p_hostname, Ref<TLSOptions> p_options, bool p_server);
	Error _handshake();
	Error _io_error(int p_result);
	void _close(Status p_status);

public:
	static void initialize();
	static void finalize() { _create = nullptr; }
	void poll() override;
	Error accept_stream(Ref<StreamPeer> p_base, Ref<TLSOptions> p_options) override;
	Error connect_to_stream(Ref<StreamPeer> p_base, const String &p_common_name, Ref<TLSOptions> p_options) override;
	Status get_status() const override { return status; }
	Ref<StreamPeer> get_stream() const override { return base; }
	void disconnect_from_stream() override;
	Error put_data(const uint8_t *p_data, int p_bytes) override;
	Error put_partial_data(const uint8_t *p_data, int p_bytes, int &r_sent) override;
	Error get_data(uint8_t *r_data, int p_bytes) override;
	Error get_partial_data(uint8_t *r_data, int p_bytes, int &r_received) override;
	int get_available_bytes() const override;
	~StreamPeerOpenSSL() override { disconnect_from_stream(); }
};
