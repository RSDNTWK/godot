/**************************************************************************/
/*  crypto_core_openssl.cpp                                               */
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
#include <openssl/rand.h>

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

const EVP_CIPHER *aes_cipher(CryptoCore::AESContext::Cipher p_cipher, size_t p_key_length) {
	using Cipher = CryptoCore::AESContext::Cipher;
	switch (p_cipher) {
		case Cipher::ECB:
			return p_key_length == 16 ? EVP_aes_128_ecb() : (p_key_length == 24 ? EVP_aes_192_ecb() : EVP_aes_256_ecb());
		case Cipher::CBC:
			return p_key_length == 16 ? EVP_aes_128_cbc() : (p_key_length == 24 ? EVP_aes_192_cbc() : EVP_aes_256_cbc());
		case Cipher::CFB:
			return p_key_length == 16 ? EVP_aes_128_cfb128() : (p_key_length == 24 ? EVP_aes_192_cfb128() : EVP_aes_256_cfb128());
		default:
			return nullptr;
	}
}

Error aes_cfb(CryptoCore::AESContext::Mode p_mode, const uint8_t *p_src, uint8_t *r_dst, size_t p_length, const uint8_t *p_key, size_t p_key_length, const uint8_t p_iv[16]) {
	CryptoCore::AESContext context;
	RETURN_IF_ERROR(context.setup(p_mode, CryptoCore::AESContext::Cipher::CFB, p_key, p_key_length, p_iv, 16));
	RETURN_IF_ERROR(context.update(p_src, p_length, r_dst, p_length));
	return context.finish(nullptr, 0);
}
} // namespace

bool CryptoCore::initialized = false;

void CryptoCore::initialize() {
	ERR_FAIL_COND(initialized);
	ERR_FAIL_COND_MSG(OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) != 1, "Failed to initialize OpenSSL.");
	initialized = true;
}

void CryptoCore::finalize() {
	// OpenSSL owns its process-wide cleanup. Calling OPENSSL_cleanup() here
	// would prevent another engine instance from initializing in this process.
	initialized = false;
}

Error CryptoCore::generate_random(uint8_t *r_buffer, size_t p_buffer_len) {
	if (p_buffer_len == 0) {
		return OK;
	}
	ERR_FAIL_NULL_V(r_buffer, ERR_INVALID_PARAMETER);
#ifndef WEB_ENABLED
	if (initialized) {
		return RAND_bytes_ex(nullptr, r_buffer, p_buffer_len, 0) == 1 ? OK : FAILED;
	}
#endif
	// Before core registration and on Web, use the platform entropy source.
	while (p_buffer_len > 0) {
		const int chunk = static_cast<int>(MIN(p_buffer_len, size_t(INT_MAX)));
		RETURN_IF_ERROR(OS::get_singleton()->get_entropy(r_buffer, chunk));
		p_buffer_len -= chunk;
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

CryptoCore::AESContext::AESContext() = default;

CryptoCore::AESContext::~AESContext() {
	reset();
}

void CryptoCore::AESContext::reset() {
	EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX *>(ctx));
	ctx = nullptr;
}

Error CryptoCore::AESContext::setup(Mode p_mode, Cipher p_cipher, const uint8_t *p_key, size_t p_key_length, const uint8_t *p_iv, size_t p_iv_size) {
	reset();
	if (p_mode == Mode::NONE) {
		return OK;
	}
	if ((p_mode != Mode::ENCRYPT && p_mode != Mode::DECRYPT) || !p_key || (p_key_length != 16 && p_key_length != 24 && p_key_length != 32)) {
		return ERR_INVALID_PARAMETER;
	}
	const EVP_CIPHER *cipher = aes_cipher(p_cipher, p_key_length);
	if (!cipher || p_iv_size != size_t(EVP_CIPHER_get_iv_length(cipher)) || (p_iv_size && !p_iv)) {
		return ERR_INVALID_PARAMETER;
	}

	EVP_CIPHER_CTX *state = EVP_CIPHER_CTX_new();
	ERR_FAIL_NULL_V(state, ERR_OUT_OF_MEMORY);
	if (EVP_CipherInit_ex(state, cipher, nullptr, p_key, p_iv, p_mode == Mode::ENCRYPT) != 1 ||
			EVP_CIPHER_CTX_set_padding(state, 0) != 1) {
		EVP_CIPHER_CTX_free(state);
		return FAILED;
	}
	ctx = state;
	return OK;
}

Error CryptoCore::AESContext::update(const uint8_t *p_src, size_t p_src_size, uint8_t *r_dst, size_t p_dst_size) {
	EVP_CIPHER_CTX *state = static_cast<EVP_CIPHER_CTX *>(ctx);
	if (!state) {
		return ERR_UNCONFIGURED;
	}
	// Godot consumes one output byte per input byte. Without padding, ECB
	// and CBC require complete blocks, whereas CFB permits partial blocks.
	const int block_size = EVP_CIPHER_CTX_get_block_size(state);
	if (p_dst_size != p_src_size || (p_src_size && (!p_src || !r_dst)) || block_size <= 0 || p_src_size % block_size) {
		return ERR_INVALID_PARAMETER;
	}
	// EVP takes an int length. Keep every chunk block-aligned, including for
	// encrypted packs larger than INT_MAX, without reinitializing the IV.
	const size_t max_chunk = INT_MAX - INT_MAX % 16;
	while (p_src_size > 0) {
		const int chunk = static_cast<int>(MIN(p_src_size, max_chunk));
		int written = 0;
		if (EVP_CipherUpdate(state, r_dst, &written, p_src, chunk) != 1 || written != chunk) {
			reset();
			return FAILED;
		}
		p_src += chunk;
		p_src_size -= chunk;
		r_dst += written;
	}
	return OK;
}

Error CryptoCore::AESContext::finish(uint8_t *r_dst, size_t p_dst_size) {
	if (!ctx) {
		return ERR_UNCONFIGURED;
	}
	uint8_t tail[EVP_MAX_BLOCK_LENGTH];
	int written = 0;
	const bool success = EVP_CipherFinal_ex(static_cast<EVP_CIPHER_CTX *>(ctx), tail, &written) == 1 && written == 0;
	reset();
	return success && p_dst_size == 0 ? OK : FAILED;
}

Error CryptoCore::encrypt_cfb(const uint8_t *p_src, uint8_t *r_dst, size_t p_length, const uint8_t *p_key, size_t p_key_length, const uint8_t p_iv[16]) {
	return aes_cfb(AESContext::Mode::ENCRYPT, p_src, r_dst, p_length, p_key, p_key_length, p_iv);
}

Error CryptoCore::decrypt_cfb(const uint8_t *p_src, uint8_t *r_dst, size_t p_length, const uint8_t *p_key, size_t p_key_length, const uint8_t p_iv[16]) {
	return aes_cfb(AESContext::Mode::DECRYPT, p_src, r_dst, p_length, p_key, p_key_length, p_iv);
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
