/**************************************************************************/
/*  image_loader_tinyexr.cpp                                              */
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

#include "image_loader_tinyexr.h"

#include "core/io/file_access_memory.h"

#include <exr.h>

namespace {
struct EXRReadState {
	exr_context *context = exr_context_create(nullptr, nullptr);
	exr_reader *reader = nullptr;
	exr_part part = {};

	~EXRReadState() {
		exr_part_free(nullptr, &part);
		exr_reader_close(reader);
		exr_context_destroy(context);
	}
};

float exr_read_sample(const exr_part &p_part, int p_channel, int p_pixel) {
	const void *data = p_part.images[p_channel];
	switch (p_part.header.channels[p_channel].pixel_type) {
		case EXR_PIXEL_HALF:
			return Math::halfptr_to_float(static_cast<const uint16_t *>(data) + p_pixel);
		case EXR_PIXEL_FLOAT:
			return static_cast<const float *>(data)[p_pixel];
		case EXR_PIXEL_UINT:
			return static_cast<float>(static_cast<const uint32_t *>(data)[p_pixel]);
	}
	return 0.0f;
}
} // namespace

Error ImageLoaderTinyEXR::load_image(Ref<Image> p_image, Ref<FileAccess> f, BitField<ImageFormatLoader::LoaderFlags> p_flags, float p_scale) {
	const uint64_t length = f->get_length();
	ERR_FAIL_COND_V(length == 0 || length > SIZE_MAX || length > INT64_MAX, ERR_FILE_CORRUPT);
	Vector<uint8_t> src;
	ERR_FAIL_COND_V(src.resize(length) != OK, ERR_OUT_OF_MEMORY);
	ERR_FAIL_COND_V(f->get_buffer(src.ptrw(), length) != length, ERR_FILE_CORRUPT);

	// The in-memory reader borrows src. Parse every part header and offset
	// table first, then decode only the first flat part with image channels.
	EXRReadState state;
	ERR_FAIL_NULL_V(state.context, ERR_OUT_OF_MEMORY);
	exr_result result = exr_reader_open_memory_ctx(state.context, src.ptr(), src.size(), nullptr, &state.reader);
	ERR_FAIL_COND_V_MSG(result != EXR_SUCCESS, ERR_FILE_CORRUPT, exr_result_string(result));
	result = exr_reader_parse_header(state.reader);
	ERR_FAIL_COND_V_MSG(result != EXR_SUCCESS, ERR_FILE_CORRUPT, exr_result_string(result));

	for (int part_idx = 0; part_idx < exr_reader_num_parts(state.reader); part_idx++) {
		const exr_header *header = exr_reader_part_header(state.reader, part_idx);
		if (!header || (header->part_type != EXR_PART_SCANLINE && header->part_type != EXR_PART_TILED)) {
			continue;
		}
		int channels[4] = { -1, -1, -1, -1 };
		int luminance = -1;
		bool use_half = false;
		for (int i = 0; i < header->num_channels; i++) {
			const exr_channel &channel = header->channels[i];
			if (channel.name[1] != '\0') {
				continue;
			}
			switch (channel.name[0]) {
				case 'R': channels[0] = i; break;
				case 'G': channels[1] = i; break;
				case 'B': channels[2] = i; break;
				case 'A': channels[3] = i; break;
				case 'Y': luminance = i; break;
			}
		}
		if (channels[0] == -1 && luminance != -1) {
			channels[0] = channels[1] = channels[2] = luminance;
		}
		if (channels[0] == -1 || (channels[2] != -1 && channels[1] == -1)) {
			continue;
		}
		int count = 4;
		while (channels[count - 1] == -1) {
			count--;
		}
		for (int c = 0; c < count; c++) {
			if (channels[c] >= 0) {
				const exr_channel &channel = header->channels[channels[c]];
				ERR_FAIL_COND_V(channel.x_sampling != 1 || channel.y_sampling != 1, ERR_UNAVAILABLE);
				use_half |= channel.pixel_type == EXR_PIXEL_HALF;
			}
		}
		const int64_t width = int64_t(header->data_window.max_x) - header->data_window.min_x + 1;
		const int64_t height = int64_t(header->data_window.max_y) - header->data_window.min_y + 1;
		ERR_FAIL_COND_V(width < 1 || width > Image::MAX_WIDTH || height < 1 || height > Image::MAX_HEIGHT || width * height > Image::MAX_PIXELS, ERR_FILE_CORRUPT);

		// TinyEXR 3.5 assembles the base level of tiled parts into planar rows.
		result = exr_reader_read_part(state.reader, part_idx, &state.part);
		ERR_FAIL_COND_V_MSG(result != EXR_SUCCESS, ERR_FILE_CORRUPT, exr_result_string(result));
		const exr_part &part = state.part;
		ERR_FAIL_COND_V(!part.images || part.width != width || part.height != height || part.header.num_channels != header->num_channels, ERR_FILE_CORRUPT);
		for (int c = 0; c < count; c++) {
			ERR_FAIL_COND_V(channels[c] >= 0 && !part.images[channels[c]], ERR_FILE_CORRUPT);
		}

		static constexpr Image::Format half_formats[] = { Image::FORMAT_RH, Image::FORMAT_RGH, Image::FORMAT_RGBH, Image::FORMAT_RGBAH };
		static constexpr Image::Format float_formats[] = { Image::FORMAT_RF, Image::FORMAT_RGF, Image::FORMAT_RGBF, Image::FORMAT_RGBAF };
		const int pixels = width * height;
		Vector<uint8_t> data;
		ERR_FAIL_COND_V(data.resize(int64_t(pixels) * count * (use_half ? 2 : 4)) != OK, ERR_OUT_OF_MEMORY);
		uint8_t *dst = data.ptrw();
		for (int i = 0; i < pixels; i++) {
			Color color;
			for (int c = 0; c < count; c++) {
				if (channels[c] >= 0) {
					color[c] = exr_read_sample(part, channels[c], i);
				}
			}
			if (p_flags & FLAG_FORCE_LINEAR) {
				color = color.srgb_to_linear();
			}
			for (int c = 0; c < count; c++) {
				if (use_half) {
					reinterpret_cast<uint16_t *>(dst)[i * count + c] = Math::make_half_float(color[c]);
				} else {
					reinterpret_cast<float *>(dst)[i * count + c] = color[c];
				}
			}
		}
		p_image->set_data(part.width, part.height, false, use_half ? half_formats[count - 1] : float_formats[count - 1], data);
		return OK;
	}
	return ERR_UNAVAILABLE;
}

void ImageLoaderTinyEXR::get_recognized_extensions(List<String> *p_extensions) const {
	p_extensions->push_back("exr");
}

static Ref<Image> _tinyexr_mem_loader_func(const uint8_t *p_exr, int p_size) {
	Ref<FileAccessMemory> memfile;
	memfile.instantiate();
	Error open_memfile_error = memfile->open_custom(p_exr, p_size);
	ERR_FAIL_COND_V_MSG(open_memfile_error, Ref<Image>(), "Could not create memfile for EXR image buffer.");

	Ref<Image> img;
	img.instantiate();
	Error load_error = ImageLoaderTinyEXR().load_image(img, memfile, false, 1.0f);
	ERR_FAIL_COND_V_MSG(load_error, Ref<Image>(), "Failed to load EXR image.");
	return img;
}

ImageLoaderTinyEXR::ImageLoaderTinyEXR() {
	Image::_exr_mem_loader_func = _tinyexr_mem_loader_func;
}
