/**************************************************************************/
/*  exr_zlib.c                                                            */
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

// TinyEXR's ZIP, ZIPS and PXR24 codecs use the same zlib as the engine.
#include <exr_internal.h>

#include <limits.h>
#include <zlib.h>

exr_result exr_inflate_zlib(const uint8_t *p_src, size_t p_size, uint8_t *r_dst, size_t p_capacity, size_t *r_size) {
	if (p_size > ULONG_MAX || p_capacity > ULONG_MAX) {
		return EXR_ERROR_UNSUPPORTED;
	}
	uLongf size = (uLongf)p_capacity;
	int result = uncompress(r_dst, &size, p_src, (uLong)p_size);
	if (result != Z_OK) {
		return result == Z_MEM_ERROR ? EXR_ERROR_OUT_OF_MEMORY : EXR_ERROR_CORRUPT;
	}
	*r_size = size;
	return EXR_SUCCESS;
}

exr_result exr_deflate_zlib(const exr_allocator *p_allocator, const uint8_t *p_src, size_t p_size, exr_out_buf *r_out) {
	if (p_size > ULONG_MAX) {
		return r_out->status = EXR_ERROR_UNSUPPORTED;
	}
	uLongf size = compressBound((uLong)p_size);
	if (size < p_size) {
		return r_out->status = EXR_ERROR_OUT_OF_MEMORY;
	}
	uint8_t *data = p_allocator->alloc(p_allocator->user, size);
	if (!data) {
		return r_out->status = EXR_ERROR_OUT_OF_MEMORY;
	}
	int result = compress2(data, &size, p_src, (uLong)p_size, Z_DEFAULT_COMPRESSION);
	if (result != Z_OK) {
		p_allocator->free(p_allocator->user, data);
		return r_out->status = result == Z_MEM_ERROR ? EXR_ERROR_OUT_OF_MEMORY : EXR_ERROR_CORRUPT;
	}
	r_out->data = data;
	r_out->size = size;
	return r_out->status = EXR_SUCCESS;
}


uint32_t exr_adler32(const uint8_t *p_data, size_t p_size, uint32_t p_adler) {
	return (uint32_t)adler32_z(p_adler, p_data, p_size);
}
