/**************************************************************************/
/*  test_pck_packer.cpp                                                   */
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

TEST_FORCE_LINK(test_pck_packer)

#include "core/crypto/crypto_core.h"
#include "core/io/delta_encoding.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/file_access_encrypted.h"
#include "core/io/file_access_pack.h"
#include "core/io/pck_lzma.h"
#include "core/io/pck_packer.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "tests/test_utils.h"

#ifdef TOOLS_ENABLED
#include "editor/export/editor_export_platform.h"
#include "editor/export/pck_compression_cache.h"
#endif

namespace TestPCKPacker {

struct TestPackPath {
	String name = "pck_test_" + uitos(OS::get_singleton()->get_ticks_usec()) + ".bin";
	String path = "res://" + name;

	~TestPackPath() {
		PackedData::get_singleton()->remove_path(path);
	}
};

TEST_CASE("[PCKPacker] Read the original directory formats as well as v5") {
	const Vector<uint8_t> contents = String("Legacy pack test").to_utf8_buffer();
	uint8_t digest[16];
	REQUIRE(CryptoCore::md5(contents.ptr(), contents.size(), digest) == OK);
	for (int version = 2; version <= 5; version++) {
		TestPackPath entry;
		Ref<FileAccess> file = FileAccess::create_temp(FileAccess::WRITE_READ, "version", "pck", true);
		REQUIRE(file.is_valid());
		const String filename = file->get_path();
		file->store_32(PACK_HEADER_MAGIC);
		file->store_32(version);
		file->store_32(4);
		file->store_32(7);
		file->store_32(2);
		file->store_32(PACK_REL_FILEBASE);
		file->store_64(256);
		if (version >= 3) {
			file->store_64(104); // v2 stores the directory directly after the reserved header.
		}
		for (int i = 0; i < 16; i++) {
			file->store_32(0);
		}
		file->store_32(1);
		const int name_length = entry.name.length();
		const int padded_length = (name_length + 3) & ~3;
		file->store_32(padded_length);
		file->store_string(entry.name);
		for (int i = name_length; i < padded_length; i++) {
			file->store_8(0);
		}
		file->store_64(0);
		file->store_64(contents.size());
		if (version == 5) {
			file->store_64(contents.size());
		}
		file->store_buffer(digest, sizeof(digest));
		file->store_32(0);
		file->seek(256);
		REQUIRE(file->store_buffer(contents));
		file.unref();

		REQUIRE(PackedData::get_singleton()->add_pack(filename, true, 0) == OK);
		CHECK(FileAccess::get_file_as_bytes(entry.path) == contents);
		DirAccess::remove_absolute(filename);
	}
}

TEST_CASE("[PCKLzma] Compressed encrypted entries and delta patches decode in storage order") {
	PackedSourcePCK source;
	TestPackPath entry;
	Vector<uint8_t> key;
	key.resize(32);
	memcpy(key.ptrw(), script_encryption_key, 32);
#ifdef TOOLS_ENABLED
	constexpr uint8_t empty_key[32] = {};
	if (memcmp(script_encryption_key, empty_key, sizeof(empty_key)) == 0) {
		key.fill(42); // Exercise the editor-supplied patch key.
	}
#endif
	Vector<uint8_t> base;
	base.resize(4096);
	base.fill(17);
	Vector<uint8_t> changed = base;
	changed.write[77] = 234;
	Vector<uint8_t> delta;
	REQUIRE(DeltaEncoding::encode_delta(base, changed, delta, 3) == OK);

	Ref<FileAccess> file = FileAccess::create_temp(FileAccess::WRITE_READ, "pck_delta", "bin", true);
	REQUIRE(file.is_valid());
	const String filename = file->get_path();
	file->store_8(0); // Leave a nonzero offset for the base file.
	for (bool patch : { false, true }) {
		const Vector<uint8_t> &data = patch ? delta : base;
		Vector<uint8_t> compressed;
		REQUIRE(compress_lzma2(data, compressed, PCKLzmaOptions()) == OK);
		const uint64_t start = file->get_position();
		Ref<FileAccessEncrypted> encrypted;
		encrypted.instantiate();
		REQUIRE(encrypted->open_and_parse(file, key, FileAccessEncrypted::MODE_WRITE_AES256, false) == OK);
		REQUIRE(encrypted->store_buffer(compressed.ptr(), compressed.size()));
		encrypted->close();
		const uint64_t stored_size = file->get_position() - start;
		CHECK(stored_size > uint64_t(compressed.size()));
		uint8_t digest[16];
		REQUIRE(CryptoCore::md5(data.ptr(), data.size(), digest) == OK);
		PackedData::get_singleton()->add_path(filename, entry.path, start, data.size(), stored_size, digest, &source, true, true, false, patch, true);
	}
	file.unref();
	Ref<FileAccess> reader = PackedData::get_singleton()->try_open_path(entry.path, key);
	REQUIRE(reader.is_valid());
	CHECK(reader->get_buffer(reader->get_length()) == changed);
	reader.unref();
	DirAccess::remove_absolute(filename);
}

TEST_CASE("[PCKLzma] Tiny independent entries use a small decoder dictionary") {
	for (int threads : { 1, 16 }) {
		PCKLzmaOptions options;
		options.threads = threads;
		for (int size : { 1, 31, 4096 }) {
			Vector<uint8_t> input;
			input.resize(size);
			for (int i = 0; i < size; i++) {
				input.write[i] = uint8_t(i * 37);
			}
			Vector<uint8_t> compressed;
			REQUIRE(compress_lzma2(input, compressed, options) == OK);
			REQUIRE(compressed.size() > 1);
			CHECK_MESSAGE(compressed[0] == 0, "A payload of at most 4 KiB must not request a 256 MiB decoder dictionary.");
			Vector<uint8_t> decoded;
			REQUIRE(decompress_lzma2(compressed.ptr(), compressed.size(), input.size(), decoded) == OK);
			CHECK(decoded == input);
		}
	}
}

TEST_CASE("[PCKLzma] Memory input round trips mixed and incompressible entries") {
	for (int threads : { 1, 16 }) {
		PCKLzmaOptions options;
		options.threads = threads;
		for (bool repeating : { false, true }) {
			Vector<uint8_t> input;
			input.resize(1024 * 1024 + 17);
			uint32_t state = 0x8a75c193;
			for (int i = 0; i < input.size(); i++) {
				state ^= state << 13;
				state ^= state >> 17;
				state ^= state << 5;
				input.write[i] = repeating && i >= 65536 ? input[i % 65536] : uint8_t(state);
			}
			Vector<uint8_t> compressed;
			REQUIRE(compress_lzma2(input, compressed, options) == OK);
			Vector<uint8_t> decoded;
			REQUIRE(decompress_lzma2(compressed.ptr(), compressed.size(), input.size(), decoded) == OK);
			CHECK(decoded == input);
			if (repeating) {
				CHECK(compressed.size() < input.size() / 2);
			}
		}
	}
}

TEST_CASE("[PCKLzma] Empty input clears a previous result") {
	Vector<uint8_t> compressed;
	compressed.push_back(123);
	CHECK(compress_lzma2(Vector<uint8_t>(), compressed, PCKLzmaOptions()) == OK);
	CHECK(compressed.is_empty());
}

#ifdef TOOLS_ENABLED
struct CompressionCacheFixture {
	String path = TestUtils::get_temp_path("pck_compression_cache_" + uitos(OS::get_singleton()->get_ticks_usec()));
	~CompressionCacheFixture() {
		Ref<DirAccess> dir = DirAccess::open(path);
		if (dir.is_valid()) {
			for (const String &name : dir->get_files()) {
				DirAccess::remove_absolute(path.path_join(name));
			}
			dir.unref();
			DirAccess::remove_absolute(path);
		}
	}
};

static Vector<uint8_t> cache_input(uint8_t p_value = 42) {
	Vector<uint8_t> input;
	input.resize(1024 * 1024);
	input.fill(p_value);
	return input;
}

TEST_CASE("[PCKLzmaCache] Exact input and every encoder setting invalidate the key") {
	Vector<uint8_t> input = cache_input();
	PCKLzmaOptions options;
	const String key = PCKCompressionCache::make_key(input, options);
	CHECK(key.length() == 64);
	CHECK(PCKCompressionCache::make_key(input, options) == key);
	input.write[0]++;
	CHECK(PCKCompressionCache::make_key(input, options) != key);
	input.write[0]--;
	for (int field = 0; field < 5; field++) {
		PCKLzmaOptions changed = options;
		switch (field) {
			case 0: changed.compression_level = 7; break;
			case 1: changed.dictionary_size_mb = 128; break;
			case 2: changed.word_size = 32; break;
			case 3: changed.threads = 16; break;
			case 4: changed.memory_usage_percent = 70; break;
		}
		CHECK(PCKCompressionCache::make_key(input, changed) != key);
	}
}

TEST_CASE("[PCKLzmaCache] Compressed entries survive reopening and validate exact bytes") {
	CompressionCacheFixture fixture;
	PCKCompressionCache cache(fixture.path);
	REQUIRE(cache.is_available());
	const Vector<uint8_t> input = cache_input();
	PCKLzmaOptions options;
	const String key = PCKCompressionCache::make_key(input, options);
	Vector<uint8_t> output;
	CHECK(cache.load(key, input, output) == PCKCompressionCache::MISS);
	Vector<uint8_t> candidate;
	REQUIRE(compress_lzma2(input, candidate, options) == OK);
	cache.store(key, input, candidate);
	CHECK(cache.load(key, input, output) == PCKCompressionCache::COMPRESSED);
	CHECK(output == candidate);
	PCKCompressionCache reopened(fixture.path);
	CHECK(reopened.load(key, input, output) == PCKCompressionCache::COMPRESSED);
	CHECK(output == candidate);
}

TEST_CASE("[PCKLzmaCache] Truncated and mismatched entries become cache misses") {
	CompressionCacheFixture fixture;
	PCKCompressionCache cache(fixture.path);
	const Vector<uint8_t> input = cache_input();
	PCKLzmaOptions options;
	const String key = PCKCompressionCache::make_key(input, options);
	Vector<uint8_t> different;
	REQUIRE(compress_lzma2(cache_input(43), different, options) == OK);
	cache.store(key, input, different);
	Vector<uint8_t> output;
	CHECK(cache.load(key, input, output) == PCKCompressionCache::MISS);
	CHECK(output.is_empty());
	CHECK_FALSE(FileAccess::exists(fixture.path.path_join(key + ".lzma2")));
	Vector<uint8_t> candidate;
	REQUIRE(compress_lzma2(input, candidate, options) == OK);
	cache.store(key, input, candidate);
	Ref<FileAccess> file = FileAccess::open(fixture.path.path_join(key + ".lzma2"), FileAccess::WRITE);
	REQUIRE(file.is_valid());
	file->store_32(123);
	file.unref();
	CHECK(cache.load(key, input, output) == PCKCompressionCache::MISS);
	CHECK(output.is_empty());
}

TEST_CASE("[PCKLzmaCache] Raw markers avoid ineffective compression without returning empty compressed data") {
	CompressionCacheFixture fixture;
	PCKCompressionCache cache(fixture.path);
	const Vector<uint8_t> input = cache_input();
	const String key = PCKCompressionCache::make_key(input, PCKLzmaOptions());
	cache.store(key, input, input);
	Vector<uint8_t> output;
	output.push_back(123);
	CHECK(cache.load(key, input, output) == PCKCompressionCache::RAW);
	CHECK(output.is_empty());
}

TEST_CASE("[PCKLzmaCache] Disk budget evicts old entries and an unavailable cache is optional") {
	CompressionCacheFixture fixture;
	const Vector<uint8_t> first = cache_input();
	const Vector<uint8_t> second = cache_input(43);
	PCKLzmaOptions options;
	Vector<uint8_t> first_candidate, second_candidate;
	REQUIRE(compress_lzma2(first, first_candidate, options) == OK);
	REQUIRE(compress_lzma2(second, second_candidate, options) == OK);
	const uint64_t budget = 2 * 92 + first_candidate.size() + second_candidate.size() - 1;
	PCKCompressionCache cache(fixture.path, budget);
	const String first_key = PCKCompressionCache::make_key(first, options);
	const String second_key = PCKCompressionCache::make_key(second, options);
	cache.store(first_key, first, first_candidate);
	cache.store(second_key, second, second_candidate);
	Vector<uint8_t> output;
	CHECK(cache.load(first_key, first, output) == PCKCompressionCache::MISS);
	CHECK(cache.load(second_key, second, output) == PCKCompressionCache::COMPRESSED);
	PCKCompressionCache disabled(String(), 0);
	CHECK_FALSE(disabled.is_available());
	disabled.store(first_key, first, first_candidate);
	CHECK(disabled.load(first_key, first, output) == PCKCompressionCache::MISS);
}

TEST_CASE("[PCKLzma] Sparse entries with matching offsets and sizes keep their own data") {
	CompressionCacheFixture fixture;
	REQUIRE(DirAccess::make_dir_recursive_absolute(fixture.path) == OK);
	Ref<EditorExportPreset> preset;
	preset.instantiate();
	EditorExportPlatform::PackData pack;
	pack.use_sparse_pck = true;
	pack.path = fixture.path.path_join("assets.sparsepck");
	uint64_t first_size = 0;
	for (int i = 0; i < 3; i++) {
		const String name = "entry" + itos(i);
		const String path = "res://" + name;
		Vector<uint8_t> data;
		data.resize(i < 2 ? 4096 : 1);
		data.fill(65 + i);
		Ref<FileAccess> file = FileAccess::open(fixture.path.path_join(name), FileAccess::WRITE);
		REQUIRE(file.is_valid());
		EditorExportPlatform::SavedData saved;
		REQUIRE(EditorExportPlatform::_store_pack_entry(file, preset, pack, path, data, saved) == OK);
		CHECK(saved.ofs == 0);
		CHECK(saved.size == uint64_t(data.size()));
		CHECK(saved.stored_size == file->get_position());
		CHECK(saved.lzma2 == (i < 2));
		if (i == 0) {
			first_size = saved.stored_size;
		} else if (i == 1) {
			CHECK(saved.stored_size == first_size);
		}
		file.unref();
		PackedData::PackedFile descriptor;
		descriptor.bundle = true;
		descriptor.pack = pack.path;
		descriptor.offset = saved.ofs;
		descriptor.size = saved.size;
		descriptor.stored_size = saved.stored_size;
		descriptor.lzma2 = saved.lzma2;
		memcpy(descriptor.md5, saved.md5.ptr(), sizeof(descriptor.md5));
		Ref<FileAccess> reader(memnew(FileAccessPack(path, descriptor)));
		REQUIRE(reader->is_open());
		CHECK(reader->get_buffer(reader->get_length()) == data);
		reader->seek_end(-1);
		CHECK(reader->get_8() == data[0]);
	}
}
#endif // TOOLS_ENABLED

TEST_CASE("[PCKPacker] Pack an empty PCK file") {
	PCKPacker pck_packer;
	const String output_pck_path = TestUtils::get_temp_path("output_empty.pck");
	CHECK_MESSAGE(
			pck_packer.pck_start(output_pck_path) == OK,
			"Starting a PCK file should return an OK error code.");

	CHECK_MESSAGE(
			pck_packer.flush() == OK,
			"Flushing the PCK should return an OK error code.");

	Error err;
	Ref<FileAccess> f = FileAccess::open(output_pck_path, FileAccess::READ, &err);
	CHECK_MESSAGE(
			err == OK,
			"The generated empty PCK file should be opened successfully.");
	CHECK_MESSAGE(
			f->get_length() >= 100,
			"The generated empty PCK file shouldn't be too small (it should have the PCK header).");
	CHECK_MESSAGE(
			f->get_length() <= 500,
			"The generated empty PCK file shouldn't be too large.");
}

TEST_CASE("[PCKPacker] Pack empty with zero alignment invalid") {
	PCKPacker pck_packer;
	const String output_pck_path = TestUtils::get_temp_path("output_empty.pck");
	ERR_PRINT_OFF;
	CHECK_MESSAGE(pck_packer.pck_start(output_pck_path, 0) != OK, "PCK with zero alignment should fail.");
	ERR_PRINT_ON;
}

TEST_CASE("[PCKPacker] Pack empty with invalid key") {
	PCKPacker pck_packer;
	const String output_pck_path = TestUtils::get_temp_path("output_empty.pck");
	ERR_PRINT_OFF;
	CHECK_MESSAGE(pck_packer.pck_start(output_pck_path, 32, "") != OK, "PCK with invalid key should fail.");
	ERR_PRINT_ON;
}

TEST_CASE("[PCKPacker] Pack a PCK file with some files and directories") {
	PCKPacker pck_packer;
	const String output_pck_path = TestUtils::get_temp_path("output_with_files.pck");
	CHECK_MESSAGE(
			pck_packer.pck_start(output_pck_path) == OK,
			"Starting a PCK file should return an OK error code.");

	const String base_dir = OS::get_singleton()->get_executable_path().get_base_dir();
	const uint64_t version_size = FileAccess::get_file_as_bytes(base_dir.path_join("../version.py")).size();
	const uint64_t initial_icon_size = FileAccess::get_file_as_bytes(base_dir.path_join("../misc/logo/icon.png")).size();
	const uint64_t svg_size = FileAccess::get_file_as_bytes(base_dir.path_join("../misc/logo/icon.svg")).size();
	const uint64_t replacement_icon_size = FileAccess::get_file_as_bytes(base_dir.path_join("../misc/logo/logo.png")).size();
	const uint64_t final_payload_size = version_size + svg_size + replacement_icon_size + String("Hello world!").to_utf8_buffer().size();

	CHECK_MESSAGE(
			pck_packer.add_file("version.py", base_dir.path_join("../version.py"), "version.py") == OK,
			"Adding a file to the PCK should return an OK error code.");
	CHECK_MESSAGE(
			pck_packer.add_file("some/directories with spaces/to/create/icon.png", base_dir.path_join("../misc/logo/icon.png")) == OK,
			"Adding a file to a new subdirectory in the PCK should return an OK error code.");
	CHECK_MESSAGE(
			pck_packer.add_file("some/directories with spaces/to/create/icon.svg", base_dir.path_join("../misc/logo/icon.svg")) == OK,
			"Adding a file to an existing subdirectory in the PCK should return an OK error code.");
	CHECK_MESSAGE(
			pck_packer.add_file("some/directories with spaces/to/create/icon.png", base_dir.path_join("../misc/logo/logo.png")) == OK,
			"Overriding a non-flushed file to an existing subdirectory in the PCK should return an OK error code.");
	CHECK_MESSAGE(
			pck_packer.add_file_from_buffer("buffer/new.txt", String("Hello world!").to_utf8_buffer()) == OK,
			"Adding a file from a buffer to the PCK in a new subdirectory should return an OK error code.");
	CHECK_MESSAGE(
			pck_packer.flush() == OK,
			"Flushing the PCK should return an OK error code.");

	Error err;
	Ref<FileAccess> f = FileAccess::open(output_pck_path, FileAccess::READ, &err);
	CHECK_MESSAGE(
			err == OK,
			"The generated non-empty PCK file should be opened successfully.");
	CHECK_MESSAGE(
			f->get_length() >= final_payload_size,
			"The generated PCK should hold the final uncompressed file payloads.");
	CHECK_MESSAGE(
			f->get_length() <= final_payload_size + initial_icon_size + 4096,
			"PCK metadata, alignment and replaced file data should have bounded overhead.");
}

} // namespace TestPCKPacker
