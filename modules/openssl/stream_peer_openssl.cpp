/**************************************************************************/
/*  stream_peer_openssl.cpp                                               */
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

#include "stream_peer_openssl.h"

#include "core/io/stream_peer_tcp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"

#include <openssl/err.h>

void StreamPeerOpenSSL::initialize() {
	_create = [](bool p_notify) -> StreamPeerTLS * { return static_cast<StreamPeerTLS *>(ClassDB::creator<StreamPeerOpenSSL>(p_notify)); };
}

int StreamPeerOpenSSL::_bio_read(BIO *p_bio, char *r_output, int p_size) {
	BIO_clear_retry_flags(p_bio);
	if (p_size <= 0) {
		return 0;
	}
	StreamPeer *stream = static_cast<StreamPeer *>(BIO_get_data(p_bio));
	int received = 0;
	const Error error = stream->get_partial_data(reinterpret_cast<uint8_t *>(r_output), p_size, received);
	if (received > 0) {
		return received;
	}
	if (error == OK || error == ERR_BUSY) {
		BIO_set_retry_read(p_bio);
		return -1;
	}
	return error == ERR_FILE_EOF ? 0 : -1;
}

int StreamPeerOpenSSL::_bio_write(BIO *p_bio, const char *p_input, int p_size) {
	BIO_clear_retry_flags(p_bio);
	if (p_size <= 0) {
		return 0;
	}
	StreamPeer *stream = static_cast<StreamPeer *>(BIO_get_data(p_bio));
	int sent = 0;
	const Error error = stream->put_partial_data(reinterpret_cast<const uint8_t *>(p_input), p_size, sent);
	if (sent > 0) {
		return sent;
	}
	if (error == OK || error == ERR_BUSY) {
		BIO_set_retry_write(p_bio);
	}
	return -1;
}

long StreamPeerOpenSSL::_bio_control(BIO *, int p_command, long, void *) {
	return p_command == BIO_CTRL_FLUSH ? 1 : 0;
}

Error StreamPeerOpenSSL::_start(Ref<StreamPeer> p_base, const String &p_hostname, Ref<TLSOptions> p_options, bool p_server) {
	ERR_FAIL_COND_V(p_base.is_null(), ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(status == STATUS_CONNECTED || status == STATUS_HANDSHAKING, ERR_ALREADY_IN_USE);
	const Error error = tls.setup(p_options, p_hostname, p_server, false);
	if (error != OK) {
		return error;
	}

	static const OpenSSLPtr<BIO_METHOD, BIO_meth_free> method = [] {
		OpenSSLPtr<BIO_METHOD, BIO_meth_free> result(BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(), "Godot StreamPeer"));
		if (!result || BIO_meth_set_read(result.get(), _bio_read) != 1 ||
				BIO_meth_set_write(result.get(), _bio_write) != 1 || BIO_meth_set_ctrl(result.get(), _bio_control) != 1) {
			result.reset();
		}
		return result;
	}();
	BIO *bio = method ? BIO_new(method.get()) : nullptr;
	if (!bio) {
		_close(STATUS_ERROR);
		return FAILED;
	}
	base = p_base;
	BIO_set_data(bio, base.ptr());
	BIO_set_init(bio, 1);
	SSL_set_bio(tls.get(), bio, bio);
	status = STATUS_HANDSHAKING;
	return _handshake();
}

Error StreamPeerOpenSSL::connect_to_stream(Ref<StreamPeer> p_base, const String &p_common_name, Ref<TLSOptions> p_options) {
	return _start(p_base, p_common_name, p_options.is_valid() ? p_options : TLSOptions::client(), false);
}

Error StreamPeerOpenSSL::accept_stream(Ref<StreamPeer> p_base, Ref<TLSOptions> p_options) {
	return _start(p_base, String(), p_options, true);
}

Error StreamPeerOpenSSL::_handshake() {
	ERR_clear_error();
	const int result = SSL_do_handshake(tls.get());
	if (result == 1) {
		if (!tls.negotiated_policy()) {
			_close(STATUS_ERROR);
			return ERR_CONNECTION_ERROR;
		}
		status = STATUS_CONNECTED;
		return OK;
	}
	return _io_error(result);
}

Error StreamPeerOpenSSL::_io_error(int p_result) {
	const int error = SSL_get_error(tls.get(), p_result);
	if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
		return OK;
	}
	if (error == SSL_ERROR_ZERO_RETURN) {
		_close(STATUS_DISCONNECTED);
		return ERR_FILE_EOF;
	}
	const long verify = SSL_get_verify_result(tls.get());
	_close(verify == X509_V_ERR_HOSTNAME_MISMATCH || verify == X509_V_ERR_IP_ADDRESS_MISMATCH ? STATUS_ERROR_HOSTNAME_MISMATCH : STATUS_ERROR);
	return ERR_CONNECTION_ERROR;
}

void StreamPeerOpenSSL::_close(Status p_status) {
	tls.clear();
	base.unref();
	pending_write_size = 0;
	status = p_status;
}

void StreamPeerOpenSSL::poll() {
	if (status == STATUS_HANDSHAKING) {
		_handshake();
	} else if (status == STATUS_CONNECTED && !pending_write_size) {
		// Peek processes close alerts and post-handshake records without consuming application bytes.
		uint8_t byte = 0;
		ERR_clear_error();
		const int result = SSL_peek(tls.get(), &byte, 1);
		if (result <= 0) {
			_io_error(result);
		}
	}
	Ref<StreamPeerTCP> tcp = base;
	if (tcp.is_valid() && tcp->get_status() != StreamPeerTCP::STATUS_CONNECTED && get_available_bytes() == 0) {
		_close(STATUS_DISCONNECTED);
	}
}

void StreamPeerOpenSSL::disconnect_from_stream() {
	if (status == STATUS_CONNECTED && !pending_write_size) {
		ERR_clear_error();
		SSL_shutdown(tls.get());
	}
	_close(STATUS_DISCONNECTED);
}

Error StreamPeerOpenSSL::put_partial_data(const uint8_t *p_data, int p_bytes, int &r_sent) {
	r_sent = 0;
	ERR_FAIL_COND_V(status != STATUS_CONNECTED, ERR_UNCONFIGURED);
	ERR_FAIL_COND_V(p_bytes < 0 || p_bytes < pending_write_size, ERR_INVALID_PARAMETER);
	if (!p_bytes) {
		return OK;
	}
	const int limit = pending_write_size ? pending_write_size : MIN(p_bytes, SSL3_RT_MAX_PLAIN_LENGTH);
	ERR_clear_error();
	const int result = SSL_write(tls.get(), p_data, limit);
	if (result > 0) {
		r_sent = result;
		pending_write_size = 0;
		return OK;
	}
	const Error error = _io_error(result);
	if (error == OK) {
		pending_write_size = limit;
	}
	return error;
}

Error StreamPeerOpenSSL::get_partial_data(uint8_t *r_data, int p_bytes, int &r_received) {
	r_received = 0;
	ERR_FAIL_COND_V(status != STATUS_CONNECTED, ERR_UNCONFIGURED);
	ERR_FAIL_COND_V(p_bytes < 0, ERR_INVALID_PARAMETER);
	if (!p_bytes) {
		return OK;
	}
	ERR_clear_error();
	const int result = SSL_read(tls.get(), r_data, p_bytes);
	if (result <= 0) {
		return _io_error(result);
	}
	r_received = result;
	return OK;
}

Error StreamPeerOpenSSL::put_data(const uint8_t *p_data, int p_bytes) {
	while (p_bytes > 0) {
		int done = 0;
		const Error error = put_partial_data(p_data, p_bytes, done);
		if (error != OK) {
			return error;
		}
		if (!done) {
			OS::get_singleton()->delay_usec(1000);
		}
		p_bytes -= done;
		p_data += done;
	}
	return OK;
}

Error StreamPeerOpenSSL::get_data(uint8_t *r_data, int p_bytes) {
	while (p_bytes > 0) {
		int done = 0;
		const Error error = get_partial_data(r_data, p_bytes, done);
		if (error != OK) {
			return error;
		}
		if (!done) {
			OS::get_singleton()->delay_usec(1000);
		}
		p_bytes -= done;
		r_data += done;
	}
	return OK;
}

int StreamPeerOpenSSL::get_available_bytes() const {
	return status == STATUS_CONNECTED ? SSL_pending(tls.get()) : 0;
}
