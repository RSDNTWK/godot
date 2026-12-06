/**************************************************************************/
/*  crypto_core_openssl.cpp                                                       */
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

#include "crypto_core.h"

#include "core/os/os.h"
#include "core/string/ustring.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <climits>
#include <cstring>

namespace {
Error digest_start(void *p_ctx, const EVP_MD *p_digest) {
	return p_ctx && EVP_DigestInit_ex(static_cast<EVP_MD_CTX *>(p_ctx), p_digest, nullptr) == 1 ? OK : FAILED;
}

Error digest_update(void *p_ctx, const uint8_t *p_src, size_t p_len) {
	return p_ctx && EVP_DigestUpdate(static_cast<EVP_MD_CTX *>(p_ctx), p_src, p_len) == 1 ? OK : FAILED;
}

Error digest_finish(void *p_ctx, unsigned char *r_hash) {
	return p_ctx && EVP_DigestFinal_ex(static_cast<EVP_MD_CTX *>(p_ctx), r_hash, nullptr) == 1 ? OK : FAILED;
}

struct AESState {
	EVP_CIPHER_CTX *cipher = EVP_CIPHER_CTX_new();
	uint8_t key[32] = {};
	size_t key_size = 0;

	~AESState() {
		EVP_CIPHER_CTX_free(cipher);
		OPENSSL_cleanse(key, sizeof(key));
	}
};

enum class AESMode { ECB,
	CBC,
	CFB };

const EVP_CIPHER *aes_cipher(AESMode p_mode, size_t p_key_size) {
	switch (p_mode) {
		case AESMode::ECB:
			return p_key_size == 16 ? EVP_aes_128_ecb() : p_key_size == 24 ? EVP_aes_192_ecb()
																		   : EVP_aes_256_ecb();
		case AESMode::CBC:
			return p_key_size == 16 ? EVP_aes_128_cbc() : p_key_size == 24 ? EVP_aes_192_cbc()
																		   : EVP_aes_256_cbc();
		case AESMode::CFB:
			return p_key_size == 16 ? EVP_aes_128_cfb128() : p_key_size == 24 ? EVP_aes_192_cfb128()
																			  : EVP_aes_256_cfb128();
	}
	return nullptr;
}

Error aes_crypt(void *p_ctx, AESMode p_mode, bool p_encrypt, size_t p_length, uint8_t *r_iv, const uint8_t *p_src, uint8_t *r_dst) {
	AESState &state = *static_cast<AESState *>(p_ctx);
	ERR_FAIL_COND_V(!state.cipher || !state.key_size, ERR_UNCONFIGURED);
	ERR_FAIL_COND_V(p_length > INT_MAX || (p_mode != AESMode::CFB && p_length % 16 != 0), ERR_INVALID_PARAMETER);
	if (!p_length) {
		return OK;
	}
	int count = 0;
	int tail = 0;
	uint8_t final_block[EVP_MAX_BLOCK_LENGTH];
	const bool success = EVP_CipherInit_ex(state.cipher, aes_cipher(p_mode, state.key_size), nullptr, state.key, r_iv, p_encrypt) == 1 &&
			EVP_CIPHER_CTX_set_padding(state.cipher, 0) == 1 &&
			EVP_CipherUpdate(state.cipher, r_dst, &count, p_src, static_cast<int>(p_length)) == 1 &&
			EVP_CipherFinal_ex(state.cipher, final_block, &tail) == 1 &&
			count == static_cast<int>(p_length) && tail == 0 &&
			(!r_iv || EVP_CIPHER_CTX_get_updated_iv(state.cipher, r_iv, 16) == 1);
	return success ? OK : FAILED;
}
} // namespace

CryptoCore::RandomGenerator::RandomGenerator() = default;
CryptoCore::RandomGenerator::~RandomGenerator() = default;

Error CryptoCore::RandomGenerator::init() {
	uint8_t probe = 0;
	const Error error = OS::get_singleton()->get_entropy(&probe, 1);
	OPENSSL_cleanse(&probe, sizeof(probe));
	ctx = error == OK ? this : nullptr;
	return error;
}

Error CryptoCore::RandomGenerator::get_random_bytes(uint8_t *r_buffer, size_t p_bytes) {
	ERR_FAIL_NULL_V(ctx, ERR_UNCONFIGURED);
	while (p_bytes > 0) {
		const int chunk = MIN(p_bytes, size_t(INT_MAX));
		const Error error = OS::get_singleton()->get_entropy(r_buffer, chunk);
		if (error != OK) {
			return error;
		}
		p_bytes -= chunk;
		r_buffer += chunk;
	}
	return OK;
}

CryptoCore::MD5Context::MD5Context() {
	ctx = EVP_MD_CTX_new();
}
CryptoCore::MD5Context::~MD5Context() {
	EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(ctx));
}
Error CryptoCore::MD5Context::start() {
	return digest_start(ctx, EVP_md5());
}
Error CryptoCore::MD5Context::update(const uint8_t *p_src, size_t p_len) {
	return digest_update(ctx, p_src, p_len);
}
Error CryptoCore::MD5Context::finish(unsigned char r_hash[16]) {
	return digest_finish(ctx, r_hash);
}
Error CryptoCore::md5(const uint8_t *p_src, size_t p_src_len, unsigned char r_hash[16]) {
	return EVP_Digest(p_src, p_src_len, r_hash, nullptr, EVP_md5(), nullptr) == 1 ? OK : FAILED;
}

CryptoCore::SHA1Context::SHA1Context() {
	ctx = EVP_MD_CTX_new();
}
CryptoCore::SHA1Context::~SHA1Context() {
	EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(ctx));
}
Error CryptoCore::SHA1Context::start() {
	return digest_start(ctx, EVP_sha1());
}
Error CryptoCore::SHA1Context::update(const uint8_t *p_src, size_t p_len) {
	return digest_update(ctx, p_src, p_len);
}
Error CryptoCore::SHA1Context::finish(unsigned char r_hash[20]) {
	return digest_finish(ctx, r_hash);
}
Error CryptoCore::sha1(const uint8_t *p_src, size_t p_src_len, unsigned char r_hash[20]) {
	return EVP_Digest(p_src, p_src_len, r_hash, nullptr, EVP_sha1(), nullptr) == 1 ? OK : FAILED;
}

CryptoCore::SHA256Context::SHA256Context() {
	ctx = EVP_MD_CTX_new();
}
CryptoCore::SHA256Context::~SHA256Context() {
	EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(ctx));
}
Error CryptoCore::SHA256Context::start() {
	return digest_start(ctx, EVP_sha256());
}
Error CryptoCore::SHA256Context::update(const uint8_t *p_src, size_t p_len) {
	return digest_update(ctx, p_src, p_len);
}
Error CryptoCore::SHA256Context::finish(unsigned char r_hash[32]) {
	return digest_finish(ctx, r_hash);
}
Error CryptoCore::sha256(const uint8_t *p_src, size_t p_src_len, unsigned char r_hash[32]) {
	return EVP_Digest(p_src, p_src_len, r_hash, nullptr, EVP_sha256(), nullptr) == 1 ? OK : FAILED;
}

CryptoCore::AESContext::AESContext() {
	ctx = memnew(AESState);
}
CryptoCore::AESContext::~AESContext() {
	memdelete(static_cast<AESState *>(ctx));
}

Error CryptoCore::AESContext::set_encode_key(const uint8_t *p_key, size_t p_bits) {
	ERR_FAIL_COND_V(p_bits != 128 && p_bits != 192 && p_bits != 256, ERR_INVALID_PARAMETER);
	AESState &state = *static_cast<AESState *>(ctx);
	OPENSSL_cleanse(state.key, sizeof(state.key));
	state.key_size = p_bits / 8;
	memcpy(state.key, p_key, state.key_size);
	return OK;
}

Error CryptoCore::AESContext::set_decode_key(const uint8_t *p_key, size_t p_bits) {
	return set_encode_key(p_key, p_bits);
}

Error CryptoCore::AESContext::encrypt_ecb(const uint8_t p_src[16], uint8_t r_dst[16]) {
	return aes_crypt(ctx, AESMode::ECB, true, 16, nullptr, p_src, r_dst);
}
Error CryptoCore::AESContext::decrypt_ecb(const uint8_t p_src[16], uint8_t r_dst[16]) {
	return aes_crypt(ctx, AESMode::ECB, false, 16, nullptr, p_src, r_dst);
}
Error CryptoCore::AESContext::encrypt_cbc(size_t p_length, uint8_t r_iv[16], const uint8_t *p_src, uint8_t *r_dst) {
	return aes_crypt(ctx, AESMode::CBC, true, p_length, r_iv, p_src, r_dst);
}
Error CryptoCore::AESContext::decrypt_cbc(size_t p_length, uint8_t r_iv[16], const uint8_t *p_src, uint8_t *r_dst) {
	return aes_crypt(ctx, AESMode::CBC, false, p_length, r_iv, p_src, r_dst);
}
Error CryptoCore::AESContext::encrypt_cfb(size_t p_length, uint8_t p_iv[16], const uint8_t *p_src, uint8_t *r_dst) {
	return aes_crypt(ctx, AESMode::CFB, true, p_length, p_iv, p_src, r_dst);
}
Error CryptoCore::AESContext::decrypt_cfb(size_t p_length, uint8_t p_iv[16], const uint8_t *p_src, uint8_t *r_dst) {
	return aes_crypt(ctx, AESMode::CFB, false, p_length, p_iv, p_src, r_dst);
}

String CryptoCore::b64_encode_str(const uint8_t *p_src, size_t p_src_len) {
	ERR_FAIL_COND_V(p_src_len > size_t(INT_MAX / 4) * 3, String());
	Vector<uint8_t> buffer;
	ERR_FAIL_COND_V(buffer.resize((p_src_len + 2) / 3 * 4 + 1) != OK, String());
	size_t length = 0;
	const Error error = b64_encode(buffer.ptrw(), buffer.size(), &length, p_src, p_src_len);
	return error == OK ? String::utf8(reinterpret_cast<const char *>(buffer.ptr()), length) : String();
}

Error CryptoCore::b64_encode(uint8_t *r_dst, size_t p_dst_len, size_t *r_len, const uint8_t *p_src, size_t p_src_len) {
	if (p_src_len == 0) {
		*r_len = 0;
		return OK;
	}
	ERR_FAIL_COND_V(p_src_len > size_t(INT_MAX / 4) * 3, FAILED);
	const size_t encoded = (p_src_len + 2) / 3 * 4;
	if (!r_dst || p_dst_len <= encoded) {
		*r_len = encoded + 1;
		return FAILED;
	}
	*r_len = EVP_EncodeBlock(r_dst, p_src, static_cast<int>(p_src_len));
	return *r_len == encoded ? OK : FAILED;
}

Error CryptoCore::b64_decode(uint8_t *r_dst, size_t p_dst_len, size_t *r_len, const uint8_t *p_src, size_t p_src_len) {
	size_t digits = 0;
	size_t padding = 0;
	bool line_padding = false;
	for (size_t i = 0; i < p_src_len; i++) {
		const uint8_t c = p_src[i];
		if (c == ' ') {
			line_padding = true;
			continue;
		}
		if (c == '\n' || (c == '\r' && i + 1 < p_src_len && p_src[i + 1] == '\n')) {
			line_padding = false;
			continue;
		}
		if (line_padding) {
			return FAILED;
		}
		if (c == '=') {
			if (++padding > 2) {
				return FAILED;
			}
		} else if (padding || !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/')) {
			return FAILED;
		}
		digits++;
	}
	if (digits % 4 != 0 || digits > INT_MAX) {
		return FAILED;
	}
	*r_len = digits / 4 * 3 - padding;
	if (!*r_len) {
		return OK;
	}
	if (!r_dst || p_dst_len < *r_len) {
		return FAILED;
	}

	uint8_t block[4096];
	size_t used = 0;
	size_t written = 0;
	for (size_t i = 0; i < p_src_len; i++) {
		const uint8_t c = p_src[i];
		if (c == ' ' || c == '\r' || c == '\n') {
			continue;
		}
		block[used++] = c;
		if (used == sizeof(block) || (written + used / 4 * 3 >= *r_len && used % 4 == 0)) {
			uint8_t decoded[sizeof(block) / 4 * 3];
			const int length = EVP_DecodeBlock(decoded, block, static_cast<int>(used));
			if (length < 0) {
				return FAILED;
			}
			const size_t count = MIN(size_t(length), *r_len - written);
			memcpy(r_dst + written, decoded, count);
			written += count;
			used = 0;
		}
	}
	return written == *r_len ? OK : FAILED;
}
