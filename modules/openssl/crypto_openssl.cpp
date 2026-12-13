/**************************************************************************/
/*  crypto_openssl.cpp                                                    */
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

#include "crypto_openssl.h"

#include "openssl_ptr.h"

#include "core/crypto/crypto_core.h"
#include "core/io/certs_compressed.gen.h"
#include "core/io/compression.h"
#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "core/os/os.h"

#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>

#include <climits>

#if defined(OPENSSL_TESTS_ENABLED) && defined(BUILTIN_CERTS_ENABLED)
#include "tests/test_macros.h"
#endif

namespace {
template <typename Base, typename Implementation>
Base *create_object(bool p_notify) {
	return static_cast<Base *>(ClassDB::creator<Implementation>(p_notify));
}

using BioPtr = OpenSSLPtr<BIO, BIO_free>;
using KeyPtr = OpenSSLPtr<EVP_PKEY, EVP_PKEY_free>;
using KeyContextPtr = OpenSSLPtr<EVP_PKEY_CTX, EVP_PKEY_CTX_free>;
using CertificatePtr = OpenSSLPtr<X509, X509_free>;

int no_password(char *, int, int, void *) {
	return 0;
}

String bio_string(BIO *p_bio) {
	char *data = nullptr;
	const long length = BIO_get_mem_data(p_bio, &data);
	return length > 0 && length <= INT_MAX ? String::utf8(data, length) : String();
}

Error save_pem(const String &p_path, const String &p_pem) {
	ERR_FAIL_COND_V(p_pem.is_empty(), ERR_INVALID_DATA);
	Error result = OK;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE, &result);
	if (file.is_null()) {
		return result;
	}
	return file->store_string(p_pem) ? OK : ERR_FILE_CANT_WRITE;
}

#ifdef BUILTIN_CERTS_ENABLED
Error load_builtin_certificates(const Ref<X509CertificateOpenSSL> &p_chain) {
	PackedByteArray data;
	RETURN_IF_ERROR(data.resize(_certs_uncompressed_size));
	const int64_t size = Compression::decompress(data.ptrw(), data.size(), _certs_compressed, _certs_compressed_size, Compression::MODE_ZSTD);
	ERR_FAIL_COND_V_MSG(size != _certs_uncompressed_size, ERR_INVALID_DATA, "Could not decompress the built-in CA certificate bundle.");
	return p_chain->load_from_memory(data.ptr(), data.size());
}

#ifdef OPENSSL_TESTS_ENABLED
TEST_CASE("[Crypto][OpenSSL] Built-in CA bundle loads independently of system certificates") {
	Ref<X509CertificateOpenSSL> chain;
	chain.instantiate();
	REQUIRE(load_builtin_certificates(chain) == OK);
	CHECK(chain->save_to_string().contains("-----BEGIN CERTIFICATE-----"));
}
#endif
#endif

const EVP_MD *digest_for(HashingContext::HashType p_hash_type) {
	switch (p_hash_type) {
		case HashingContext::HASH_SHA1:
			return EVP_sha1();
		case HashingContext::HASH_SHA256:
			return EVP_sha256();
		case HashingContext::HASH_MD5:
			return EVP_md5();
	}
	return nullptr;
}

bool set_certificate_name(X509_NAME *p_name, const String &p_text) {
	String entry;
	bool escaped = false;
	for (int i = 0; i <= p_text.length(); i++) {
		const char32_t c = i == p_text.length() ? U',' : p_text[i];
		if (escaped) {
			if (i == p_text.length()) {
				return false;
			}
			entry += String::chr(c);
			escaped = false;
		} else if (c == U'\\') {
			escaped = true;
		} else if (c == U',') {
			const int divider = entry.find("=");
			if (divider < 1) {
				return false;
			}
			const CharString attribute = entry.substr(0, divider).strip_edges().utf8();
			const CharString value = entry.substr(divider + 1).utf8();
			if (X509_NAME_add_entry_by_txt(p_name, attribute.get_data(), MBSTRING_UTF8, reinterpret_cast<const unsigned char *>(value.get_data()), value.length(), -1, 0) != 1) {
				return false;
			}
			entry.clear();
		} else {
			entry += String::chr(c);
		}
	}
	return true;
}

Vector<uint8_t> rsa_crypt(EVP_PKEY *p_key, const Vector<uint8_t> &p_input, bool p_encrypt) {
	ERR_FAIL_COND_V(!p_key || !EVP_PKEY_is_a(p_key, "RSA"), Vector<uint8_t>());
	KeyContextPtr ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, p_key, nullptr));
	const auto init = p_encrypt ? EVP_PKEY_encrypt_init : EVP_PKEY_decrypt_init;
	const auto run = p_encrypt ? EVP_PKEY_encrypt : EVP_PKEY_decrypt;
	ERR_FAIL_COND_V(!ctx || init(ctx.get()) != 1 || EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_PADDING) != 1, Vector<uint8_t>());
	size_t length = 0;
	Vector<uint8_t> output;
	ERR_FAIL_COND_V(run(ctx.get(), nullptr, &length, p_input.ptr(), p_input.size()) != 1 || output.resize(length) != OK, Vector<uint8_t>());
	ERR_FAIL_COND_V(run(ctx.get(), output.ptrw(), &length, p_input.ptr(), p_input.size()) != 1, Vector<uint8_t>());
	output.resize(length);
	return output;
}
} // namespace

void CryptoKeyOpenSSL::register_factory() {
	_create = create_object<CryptoKey, CryptoKeyOpenSSL>;
}
void X509CertificateOpenSSL::register_factory() {
	_create = create_object<X509Certificate, X509CertificateOpenSSL>;
}
void HMACContextOpenSSL::register_factory() {
	_create = create_object<HMACContext, HMACContextOpenSSL>;
}

CryptoKeyOpenSSL::~CryptoKeyOpenSSL() {
	EVP_PKEY_free(key);
}

Error CryptoKeyOpenSSL::_load(const uint8_t *p_data, int p_size, bool p_public_only) {
	ERR_FAIL_COND_V(!p_data || p_size <= 0, ERR_INVALID_DATA);
	BioPtr bio(BIO_new_mem_buf(p_data, p_size));
	ERR_FAIL_COND_V(!bio, ERR_OUT_OF_MEMORY);
	ERR_clear_error();
	KeyPtr parsed(p_public_only ? PEM_read_bio_PUBKEY(bio.get(), nullptr, no_password, nullptr) : PEM_read_bio_PrivateKey(bio.get(), nullptr, no_password, nullptr));
	if (!parsed) {
		ERR_clear_error();
		const uint8_t *next = p_data;
		parsed.reset(p_public_only ? d2i_PUBKEY(nullptr, &next, p_size) : d2i_AutoPrivateKey(nullptr, &next, p_size));
		ERR_FAIL_COND_V(!parsed || next != p_data + p_size, ERR_INVALID_DATA);
	}
	MutexLock lock(mutex);
	EVP_PKEY_free(key);
	key = parsed.release();
	public_only = p_public_only;
	return OK;
}

Error CryptoKeyOpenSSL::load(const String &p_path, bool p_public_only) {
	Error error;
	const Vector<uint8_t> data = FileAccess::get_file_as_bytes(p_path, &error);
	return error == OK && data.size() <= INT_MAX ? _load(data.ptr(), data.size(), p_public_only) : (error == OK ? ERR_INVALID_DATA : error);
}

Error CryptoKeyOpenSSL::load_from_string(const String &p_string_key, bool p_public_only) {
	const CharString pem = p_string_key.utf8();
	return _load(reinterpret_cast<const uint8_t *>(pem.get_data()), pem.length(), p_public_only);
}

String CryptoKeyOpenSSL::save_to_string(bool p_public_only) {
	MutexLock lock(mutex);
	ERR_FAIL_COND_V(!key || (public_only && !p_public_only), String());
	BioPtr bio(BIO_new(BIO_s_mem()));
	ERR_FAIL_COND_V(!bio, String());
	const int result = p_public_only ? PEM_write_bio_PUBKEY(bio.get(), key) : PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr);
	return result == 1 ? bio_string(bio.get()) : String();
}

Error CryptoKeyOpenSSL::save(const String &p_path, bool p_public_only) {
	return save_pem(p_path, save_to_string(p_public_only));
}

bool CryptoKeyOpenSSL::is_public_only() const {
	MutexLock lock(mutex);
	return public_only;
}

void X509CertificateOpenSSL::_free_chain(Vector<X509 *> &r_certs) {
	for (X509 *cert : r_certs) {
		X509_free(cert);
	}
	r_certs.clear();
}

X509CertificateOpenSSL::~X509CertificateOpenSSL() {
	_free_chain(certs);
}

Error X509CertificateOpenSSL::load_from_memory(const uint8_t *p_buffer, int p_len) {
	ERR_FAIL_COND_V(!p_buffer || p_len <= 0, ERR_INVALID_DATA);
	BioPtr bio(BIO_new_mem_buf(p_buffer, p_len));
	ERR_FAIL_COND_V(!bio, ERR_OUT_OF_MEMORY);
	Vector<X509 *> chain;
	for (;;) {
		ERR_clear_error();
		CertificatePtr cert(PEM_read_bio_X509_AUX(bio.get(), nullptr, no_password, nullptr));
		if (!cert) {
			const unsigned long error = ERR_peek_last_error();
			ERR_clear_error();
			if (error != 0 && (ERR_GET_LIB(error) != ERR_LIB_PEM || ERR_GET_REASON(error) != PEM_R_NO_START_LINE)) {
				_free_chain(chain);
				return ERR_INVALID_DATA;
			}
			break;
		}
		if (chain.push_back(cert.get()) != OK) {
			_free_chain(chain);
			return ERR_OUT_OF_MEMORY;
		}
		cert.release();
	}
	if (chain.is_empty()) {
		const uint8_t *next = p_buffer;
		CertificatePtr cert(d2i_X509(nullptr, &next, p_len));
		ERR_FAIL_COND_V(!cert || next != p_buffer + p_len, ERR_INVALID_DATA);
		ERR_FAIL_COND_V(chain.push_back(cert.get()) != OK, ERR_OUT_OF_MEMORY);
		cert.release();
	}
	MutexLock lock(mutex);
	_free_chain(certs);
	certs = std::move(chain);
	return OK;
}

Error X509CertificateOpenSSL::load(const String &p_path) {
	Error error;
	const Vector<uint8_t> data = FileAccess::get_file_as_bytes(p_path, &error);
	return error == OK && data.size() <= INT_MAX ? load_from_memory(data.ptr(), data.size()) : (error == OK ? ERR_INVALID_DATA : error);
}

Error X509CertificateOpenSSL::load_from_string(const String &p_string_key) {
	const CharString pem = p_string_key.utf8();
	return load_from_memory(reinterpret_cast<const uint8_t *>(pem.get_data()), pem.length());
}

String X509CertificateOpenSSL::save_to_string() {
	MutexLock lock(mutex);
	BioPtr bio(BIO_new(BIO_s_mem()));
	ERR_FAIL_COND_V(!bio, String());
	for (X509 *cert : certs) {
		ERR_FAIL_COND_V(PEM_write_bio_X509(bio.get(), cert) != 1, String());
	}
	return bio_string(bio.get());
}

Error X509CertificateOpenSSL::save(const String &p_path) {
	return save_pem(p_path, save_to_string());
}

HMACContextOpenSSL::~HMACContextOpenSSL() {
	EVP_MAC_CTX_free(context);
}

Error HMACContextOpenSSL::start(HashingContext::HashType p_hash_type, const PackedByteArray &p_key) {
	ERR_FAIL_COND_V(context, ERR_FILE_ALREADY_IN_USE);
	ERR_FAIL_COND_V(p_key.is_empty() || (p_hash_type != HashingContext::HASH_SHA1 && p_hash_type != HashingContext::HASH_SHA256), ERR_INVALID_PARAMETER);
	OpenSSLPtr<EVP_MAC, EVP_MAC_free> mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr));
	ERR_FAIL_COND_V(!mac, FAILED);
	OpenSSLPtr<EVP_MAC_CTX, EVP_MAC_CTX_free> candidate(EVP_MAC_CTX_new(mac.get()));
	char sha1[] = "SHA1";
	char sha256[] = "SHA256";
	const OSSL_PARAM params[] = {
		OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, p_hash_type == HashingContext::HASH_SHA1 ? sha1 : sha256, 0),
		OSSL_PARAM_construct_end(),
	};
	ERR_FAIL_COND_V(!candidate || EVP_MAC_init(candidate.get(), p_key.ptr(), p_key.size(), params) != 1, FAILED);
	context = candidate.release();
	return OK;
}

Error HMACContextOpenSSL::update(const PackedByteArray &p_data) {
	ERR_FAIL_NULL_V(context, ERR_INVALID_DATA);
	ERR_FAIL_COND_V(p_data.is_empty(), ERR_INVALID_PARAMETER);
	return EVP_MAC_update(context, p_data.ptr(), p_data.size()) == 1 ? OK : FAILED;
}

PackedByteArray HMACContextOpenSSL::finish() {
	ERR_FAIL_NULL_V(context, PackedByteArray());
	OpenSSLPtr<EVP_MAC_CTX, EVP_MAC_CTX_free> finishing(context);
	context = nullptr;
	PackedByteArray result;
	const size_t length = EVP_MAC_CTX_get_mac_size(finishing.get());
	size_t written = 0;
	ERR_FAIL_COND_V(result.resize(length) != OK || EVP_MAC_final(finishing.get(), result.ptrw(), &written, length) != 1 || written != length, PackedByteArray());
	return result;
}

Ref<X509CertificateOpenSSL> CryptoOpenSSL::default_certs;

void CryptoOpenSSL::initialize() {
	_create = create_object<Crypto, CryptoOpenSSL>;
	_load_default_certificates = _load_certificates;
	CryptoKeyOpenSSL::register_factory();
	X509CertificateOpenSSL::register_factory();
	HMACContextOpenSSL::register_factory();
}

void CryptoOpenSSL::finalize() {
	_create = nullptr;
	_load_default_certificates = nullptr;
	default_certs.unref();
	CryptoKeyOpenSSL::unregister_factory();
	X509CertificateOpenSSL::unregister_factory();
	HMACContextOpenSSL::unregister_factory();
}

void CryptoOpenSSL::_load_certificates(const String &p_path) {
	ERR_FAIL_COND(default_certs.is_valid());
	default_certs.instantiate();
	if (!p_path.is_empty()) {
		ERR_FAIL_COND_MSG(default_certs->load(p_path) != OK, "Could not load the configured CA certificates.");
		return;
	}
	const String system_certs = OS::get_singleton()->get_system_ca_certificates();
	if (!system_certs.is_empty()) {
		ERR_FAIL_COND_MSG(default_certs->load_from_string(system_certs) != OK, "Could not load system CA certificates.");
		return;
	}
#ifdef BUILTIN_CERTS_ENABLED
	ERR_FAIL_COND_MSG(load_builtin_certificates(default_certs) != OK, "Could not load the built-in CA certificates.");
#endif
}

PackedByteArray CryptoOpenSSL::generate_random_bytes(int p_bytes) {
	PackedByteArray result;
	ERR_FAIL_COND_V(p_bytes < 0 || result.resize(p_bytes) != OK, PackedByteArray());
	ERR_FAIL_COND_V(CryptoCore::generate_random(result.ptrw(), p_bytes) != OK, PackedByteArray());
	return result;
}

Ref<CryptoKey> CryptoOpenSSL::generate_rsa(int p_bytes) {
	ERR_FAIL_COND_V(p_bytes <= 0, nullptr);
	KeyPtr key(EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", static_cast<size_t>(p_bytes)));
	ERR_FAIL_COND_V(!key, nullptr);
	Ref<CryptoKeyOpenSSL> result;
	result.instantiate();
	result->key = key.release();
	result->public_only = false;
	return result;
}

Ref<X509Certificate> CryptoOpenSSL::generate_self_signed_certificate(Ref<CryptoKey> p_key, const String &p_issuer_name, const String &p_not_before, const String &p_not_after) {
	Ref<CryptoKeyOpenSSL> key = p_key;
	ERR_FAIL_COND_V(key.is_null(), nullptr);
	MutexLock lock(key->mutex);
	ERR_FAIL_COND_V(!key->key || key->public_only, nullptr);
	CertificatePtr cert(X509_new());
	ERR_FAIL_COND_V(!cert, nullptr);
	X509_NAME *name = X509_get_subject_name(cert.get());
	const CharString not_before = (p_not_before + "Z").utf8();
	const CharString not_after = (p_not_after + "Z").utf8();
	OpenSSLPtr<BIGNUM, BN_free> serial(BN_new());
	OpenSSLPtr<X509_EXTENSION, X509_EXTENSION_free> constraints(X509V3_EXT_conf_nid(nullptr, nullptr, NID_basic_constraints, "critical,CA:TRUE,pathlen:0"));
	ERR_FAIL_COND_V(!serial || !constraints || BN_rand(serial.get(), 159, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY) != 1 ||
					!BN_to_ASN1_INTEGER(serial.get(), X509_get_serialNumber(cert.get())) ||
					X509_set_version(cert.get(), 2) != 1 || !set_certificate_name(name, p_issuer_name) ||
					X509_set_issuer_name(cert.get(), name) != 1 || X509_set_pubkey(cert.get(), key->key) != 1 ||
					ASN1_TIME_set_string_X509(X509_getm_notBefore(cert.get()), not_before.get_data()) != 1 ||
					ASN1_TIME_set_string_X509(X509_getm_notAfter(cert.get()), not_after.get_data()) != 1 ||
					X509_add_ext(cert.get(), constraints.get(), -1) != 1 || X509_sign(cert.get(), key->key, EVP_sha256()) <= 0,
			nullptr);
	Ref<X509CertificateOpenSSL> result;
	result.instantiate();
	ERR_FAIL_COND_V(result->certs.push_back(cert.get()) != OK, nullptr);
	cert.release();
	return result;
}

Vector<uint8_t> CryptoOpenSSL::sign(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, Ref<CryptoKey> p_key) {
	const EVP_MD *digest = digest_for(p_hash_type);
	Ref<CryptoKeyOpenSSL> key = p_key;
	ERR_FAIL_COND_V(!digest || p_hash.size() != EVP_MD_get_size(digest) || key.is_null(), Vector<uint8_t>());
	MutexLock lock(key->mutex);
	ERR_FAIL_COND_V(!key->key || key->public_only, Vector<uint8_t>());
	KeyContextPtr ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, key->key, nullptr));
	ERR_FAIL_COND_V(!ctx || EVP_PKEY_sign_init(ctx.get()) != 1 || EVP_PKEY_CTX_set_signature_md(ctx.get(), digest) != 1, Vector<uint8_t>());
	size_t size = 0;
	Vector<uint8_t> result;
	ERR_FAIL_COND_V(EVP_PKEY_sign(ctx.get(), nullptr, &size, p_hash.ptr(), p_hash.size()) != 1 ||
					result.resize(size) != OK || EVP_PKEY_sign(ctx.get(), result.ptrw(), &size, p_hash.ptr(), p_hash.size()) != 1,
			Vector<uint8_t>());
	result.resize(size);
	return result;
}

bool CryptoOpenSSL::verify(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, const Vector<uint8_t> &p_signature, Ref<CryptoKey> p_key) {
	const EVP_MD *digest = digest_for(p_hash_type);
	Ref<CryptoKeyOpenSSL> key = p_key;
	ERR_FAIL_COND_V(!digest || p_hash.size() != EVP_MD_get_size(digest) || key.is_null(), false);
	MutexLock lock(key->mutex);
	ERR_FAIL_COND_V(!key->key, false);
	KeyContextPtr ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, key->key, nullptr));
	return ctx && EVP_PKEY_verify_init(ctx.get()) == 1 && EVP_PKEY_CTX_set_signature_md(ctx.get(), digest) == 1 &&
			EVP_PKEY_verify(ctx.get(), p_signature.ptr(), p_signature.size(), p_hash.ptr(), p_hash.size()) == 1;
}

Vector<uint8_t> CryptoOpenSSL::encrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_plaintext) {
	Ref<CryptoKeyOpenSSL> key = p_key;
	ERR_FAIL_COND_V(key.is_null(), Vector<uint8_t>());
	MutexLock lock(key->mutex);
	return rsa_crypt(key->key, p_plaintext, true);
}

Vector<uint8_t> CryptoOpenSSL::decrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_ciphertext) {
	Ref<CryptoKeyOpenSSL> key = p_key;
	ERR_FAIL_COND_V(key.is_null(), Vector<uint8_t>());
	MutexLock lock(key->mutex);
	ERR_FAIL_COND_V(key->public_only, Vector<uint8_t>());
	return rsa_crypt(key->key, p_ciphertext, false);
}
