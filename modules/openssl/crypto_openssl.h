/**************************************************************************/
/*  crypto_openssl.h                                                      */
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

#include "core/crypto/crypto.h"
#include "core/os/mutex.h"

#include <openssl/evp.h>
#include <openssl/x509.h>

class CryptoKeyOpenSSL : public CryptoKey {
	GDSOFTCLASS(CryptoKeyOpenSSL, CryptoKey);

	mutable Mutex mutex;
	EVP_PKEY *key = nullptr;
	bool public_only = true;
	Error _load(const uint8_t *p_data, int p_size, bool p_public_only);

public:
	static void register_factory();
	static void unregister_factory() { _create = nullptr; }
	Error load(const String &p_path, bool p_public_only) override;
	Error save(const String &p_path, bool p_public_only) override;
	String save_to_string(bool p_public_only) override;
	Error load_from_string(const String &p_string_key, bool p_public_only) override;
	bool is_public_only() const override;
	~CryptoKeyOpenSSL() override;

	friend class CryptoOpenSSL;
	friend class OpenSSLTLS;
};

class X509CertificateOpenSSL : public X509Certificate {
	GDSOFTCLASS(X509CertificateOpenSSL, X509Certificate);

	Mutex mutex;
	Vector<X509 *> certs;
	static void _free_chain(Vector<X509 *> &r_certs);

public:
	static void register_factory();
	static void unregister_factory() { _create = nullptr; }
	Error load(const String &p_path) override;
	Error load_from_memory(const uint8_t *p_buffer, int p_len) override;
	Error save(const String &p_path) override;
	String save_to_string() override;
	Error load_from_string(const String &p_string_key) override;
	~X509CertificateOpenSSL() override;

	friend class CryptoOpenSSL;
	friend class OpenSSLTLS;
};

class HMACContextOpenSSL : public HMACContext {
	EVP_MAC_CTX *context = nullptr;

public:
	static void register_factory();
	static void unregister_factory() { _create = nullptr; }
	Error start(HashingContext::HashType p_hash_type, const PackedByteArray &p_key) override;
	Error update(const PackedByteArray &p_data) override;
	PackedByteArray finish() override;
	~HMACContextOpenSSL() override;
};

class CryptoOpenSSL : public Crypto {
	static Ref<X509CertificateOpenSSL> default_certs;
	static void _load_certificates(const String &p_path);

public:
	static void initialize();
	static void finalize();
	static Ref<X509CertificateOpenSSL> get_default_certificates() { return default_certs; }
	PackedByteArray generate_random_bytes(int p_bytes) override;
	Ref<CryptoKey> generate_rsa(int p_bytes) override;
	Ref<X509Certificate> generate_self_signed_certificate(Ref<CryptoKey> p_key, const String &p_issuer_name, const String &p_not_before, const String &p_not_after) override;
	Vector<uint8_t> sign(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, Ref<CryptoKey> p_key) override;
	bool verify(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, const Vector<uint8_t> &p_signature, Ref<CryptoKey> p_key) override;
	Vector<uint8_t> encrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_plaintext) override;
	Vector<uint8_t> decrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_ciphertext) override;
};
