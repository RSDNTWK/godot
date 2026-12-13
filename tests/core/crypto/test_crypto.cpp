/**************************************************************************/
/*  test_crypto.cpp                                                       */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_crypto)

#include "core/crypto/crypto.h"
#include "core/crypto/crypto_core.h"

namespace TestCrypto {

class _MockCrypto : public Crypto {
	virtual PackedByteArray generate_random_bytes(int p_bytes) { return PackedByteArray(); }
	virtual Ref<CryptoKey> generate_rsa(int p_bytes) { return nullptr; }
	virtual Ref<X509Certificate> generate_self_signed_certificate(Ref<CryptoKey> p_key, const String &p_issuer_name, const String &p_not_before, const String &p_not_after) { return nullptr; }

	virtual Vector<uint8_t> sign(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, Ref<CryptoKey> p_key) { return Vector<uint8_t>(); }
	virtual bool verify(HashingContext::HashType p_hash_type, const Vector<uint8_t> &p_hash, const Vector<uint8_t> &p_signature, Ref<CryptoKey> p_key) { return false; }
	virtual Vector<uint8_t> encrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_plaintext) { return Vector<uint8_t>(); }
	virtual Vector<uint8_t> decrypt(Ref<CryptoKey> p_key, const Vector<uint8_t> &p_ciphertext) { return Vector<uint8_t>(); }
	virtual PackedByteArray hmac_digest(HashingContext::HashType p_hash_type, const PackedByteArray &p_key, const PackedByteArray &p_msg) { return PackedByteArray(); }
};

PackedByteArray raw_to_pba(const uint8_t *arr, size_t len) {
	PackedByteArray pba;
	pba.resize(len);
	for (size_t i = 0; i < len; i++) {
		pba.set(i, arr[i]);
	}
	return pba;
}

TEST_CASE("[Crypto] PackedByteArray constant time compare") {
	const uint8_t hm1[] = { 144, 140, 176, 38, 88, 113, 101, 45, 71, 105, 10, 91, 248, 16, 117, 244, 189, 30, 238, 29, 219, 134, 82, 130, 212, 114, 161, 166, 188, 169, 200, 106 };
	const uint8_t hm2[] = { 80, 30, 144, 228, 108, 38, 188, 125, 150, 64, 165, 127, 221, 118, 144, 232, 45, 100, 15, 248, 193, 244, 245, 34, 116, 147, 132, 200, 110, 27, 38, 75 };
	PackedByteArray p1 = raw_to_pba(hm1, std_size(hm1));
	PackedByteArray p2 = raw_to_pba(hm2, std_size(hm2));
	_MockCrypto crypto;
	bool equal = crypto.constant_time_compare(p1, p1);
	CHECK(equal);
	equal = crypto.constant_time_compare(p1, p2);
	CHECK(!equal);
}

TEST_CASE("[Crypto] AES-256 CFB matches known ciphertext in place and across partial updates") {
	// NIST SP 800-38A, F.3.17, first two blocks.
	const PackedByteArray key = String("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4").hex_decode();
	const PackedByteArray iv = String("000102030405060708090a0b0c0d0e0f").hex_decode();
	const PackedByteArray plain = String("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51").hex_decode();
	const PackedByteArray encrypted = String("dc7e84bfda79164b7ecd8486985d386039ffed143b28b1c832113c6331e5407b").hex_decode();

	PackedByteArray data = plain;
	uint8_t *buffer = data.ptrw();
	REQUIRE(CryptoCore::encrypt_cfb(buffer, buffer, data.size(), key.ptr(), key.size(), iv.ptr()) == OK);
	CHECK(data == encrypted);
	REQUIRE(CryptoCore::decrypt_cfb(buffer, buffer, data.size(), key.ptr(), key.size(), iv.ptr()) == OK);
	CHECK(data == plain);

	using AES = CryptoCore::AESContext;
	AES ctx;
	REQUIRE(ctx.setup(AES::Mode::ENCRYPT, AES::Cipher::CFB, key.ptr(), key.size(), iv.ptr(), iv.size()) == OK);
	REQUIRE(ctx.update(plain.ptr(), 7, buffer, 7) == OK);
	REQUIRE(ctx.update(plain.ptr() + 7, plain.size() - 7, buffer + 7, data.size() - 7) == OK);
	REQUIRE(ctx.finish(nullptr, 0) == OK);
	CHECK(data == encrypted);
}

TEST_CASE("[Crypto] TLS options keep key exchange groups explicit and resettable") {
	const PackedStringArray groups = { "X25519MLKEM768", "SecP256r1MLKEM768", "SecP384r1MLKEM1024", "MLKEM512", "MLKEM768", "MLKEM1024" };
	Ref<TLSOptions> options = TLSOptions::client();
	CHECK(options->get_post_quantum_groups().is_empty());
	REQUIRE(options->set_post_quantum_groups(groups) == OK);
	ERR_PRINT_OFF;
	CHECK(options->set_post_quantum_groups({ "unknown" }) == ERR_INVALID_PARAMETER);
	CHECK(TLSOptions::client_unsafe(Ref<X509Certificate>())->set_post_quantum_groups(groups) == ERR_INVALID_PARAMETER);
	ERR_PRINT_ON;
	CHECK(options->get_post_quantum_groups() == groups);
	CHECK(options->set_post_quantum_groups({}) == OK);
	CHECK(options->get_post_quantum_groups().is_empty());
}

} // namespace TestCrypto
