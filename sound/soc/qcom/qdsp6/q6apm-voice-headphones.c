// SPDX-License-Identifier: GPL-2.0
#include <crypto/sha2.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include "q6apm-voice-headphones.h"

/* Instance IDs in the reviewed marble-call-audio 8016413c profile. */
#define VOICE_AW		0x42d3
#define VOICE_MUX	0x4006
#define VOICE_MFC	0x48ba
#define VOICE_SPLITTER	0x418e
#define VOICE_LOGGING	0x4007
#define VOICE_SINK	0x428f

struct voice_payload {
	u8 *data;
	size_t size;
	size_t capacity;
	u32 rewired;
};

int q6apm_voice_headphones_profile(const u8 *data, size_t size)
{
	/* No vendor payload is embedded. Reject other layouts before adapting. */
	static const u8 expected[SHA256_DIGEST_SIZE] = {
		0xff, 0x6c, 0x62, 0x0f, 0x18, 0xe8, 0x5b, 0xcc,
		0x60, 0x12, 0xbd, 0xdf, 0x59, 0xa2, 0xeb, 0x74,
		0x3d, 0xce, 0xbf, 0xa6, 0x9c, 0x98, 0x62, 0x2a,
		0x0c, 0x67, 0x22, 0xeb, 0xb5, 0x81, 0xbb, 0xc7,
	};
	u8 digest[SHA256_DIGEST_SIZE];

	if (size != 89720)
		return -EINVAL;
	sha256(data, size, digest);
	return memcmp(digest, expected, sizeof(digest)) ? -EINVAL : 0;
}

static bool voice_removed(u32 instance)
{
	return instance == VOICE_AW || instance == VOICE_MUX;
}

static int voice_append(struct voice_payload *out, const void *data, size_t size)
{
	if (size > out->capacity - out->size)
		return -EOVERFLOW;
	memcpy(out->data + out->size, data, size);
	out->size += size;
	return 0;
}

static int voice_parameter(struct voice_payload *out, u32 instance, u32 parameter,
			   const u8 *data, size_t size)
{
	u8 header[16] = { };
	u8 padding[8] = { };
	int ret;

	put_unaligned_le32(instance, header);
	put_unaligned_le32(parameter, header + 4);
	put_unaligned_le32(size, header + 8);
	ret = voice_append(out, header, sizeof(header));
	if (!ret)
		ret = voice_append(out, data, size);
	if (!ret)
		ret = voice_append(out, padding, ALIGN(size, 8) - size);
	return ret;
}

static int voice_modules(struct voice_payload *out, const u8 *data, size_t size)
{
	u32 groups, i, j;
	int ret;

	if (size < 4)
		return -EINVAL;
	groups = get_unaligned_le32(data);
	ret = voice_append(out, data, 4);
	data += 4;
	size -= 4;
	for (i = 0; !ret && i < groups; i++) {
		u32 count, kept = 0;
		size_t offset = out->size;

		if (size < 12)
			return -EINVAL;
		count = get_unaligned_le32(data + 8);
		ret = voice_append(out, data, 12);
		data += 12;
		size -= 12;
		if (count > size / 8)
			return -EINVAL;
		for (j = 0; !ret && j < count; j++, data += 8, size -= 8) {
			u32 instance = get_unaligned_le32(data + 4);
			u8 entry[8];

			if (voice_removed(instance))
				continue;
			memcpy(entry, data, sizeof(entry));
			if (instance == VOICE_SINK)
				put_unaligned_le32(0x07001023, entry); /* CODEC_DMA_SINK */
			ret = voice_append(out, entry, sizeof(entry));
			kept++;
		}
		if (!ret)
			put_unaligned_le32(kept, out->data + offset + 8);
	}
	return ret ? ret : size ? -EINVAL : 0;
}

static int voice_objects(struct voice_payload *out, const u8 *data, size_t size,
			 unsigned int header_size)
{
	u32 count, kept = 0, i, j;
	size_t offset = out->size;
	int ret;

	if (size < 4)
		return -EINVAL;
	count = get_unaligned_le32(data);
	ret = voice_append(out, data, 4);
	data += 4;
	size -= 4;
	for (i = 0; !ret && i < count; i++) {
		const u8 *start = data;
		u32 props;
		bool remove;

		if (size < header_size)
			return -EINVAL;
		remove = voice_removed(get_unaligned_le32(data));
		if (header_size == 20)
			remove |= voice_removed(get_unaligned_le32(data + 8));
		props = get_unaligned_le32(data + header_size - 4);
		data += header_size;
		size -= header_size;
		for (j = 0; j < props; j++) {
			u32 bytes;

			if (size < 8)
				return -EINVAL;
			bytes = get_unaligned_le32(data + 4);
			data += 8;
			size -= 8;
			if (bytes > size)
				return -EINVAL;
			data += bytes;
			size -= bytes;
		}
		if (!remove) {
			ret = voice_append(out, start, data - start);
			kept++;
		}
	}
	if (!ret)
		put_unaligned_le32(kept, out->data + offset);
	return ret ? ret : size ? -EINVAL : 0;
}

static int voice_connections(struct voice_payload *out, const u8 *data, size_t size)
{
	u32 count, kept = 0, i;
	size_t offset = out->size;
	int ret;

	if (size < 4)
		return -EINVAL;
	count = get_unaligned_le32(data);
	if (count != (size - 4) / 16 || (size - 4) % 16)
		return -EINVAL;
	ret = voice_append(out, data, 4);
	data += 4;
	for (i = 0; !ret && i < count; i++, data += 16) {
		u32 src = get_unaligned_le32(data), dst = get_unaligned_le32(data + 8);
		u8 entry[16];

		memcpy(entry, data, sizeof(entry));
		if (get_unaligned_le32(data + 4) == 1 && get_unaligned_le32(data + 12) == 2 &&
		    src == VOICE_MFC && dst == VOICE_AW) {
			put_unaligned_le32(VOICE_SPLITTER, entry + 8);
			out->rewired |= 1;
		} else if (get_unaligned_le32(data + 4) == 1 &&
			   get_unaligned_le32(data + 12) == 2 &&
			   src == VOICE_SPLITTER && dst == VOICE_MUX) {
			put_unaligned_le32(VOICE_LOGGING, entry + 8);
			out->rewired |= 2;
		} else if (voice_removed(src) || voice_removed(dst)) {
			continue;
		}
		ret = voice_append(out, entry, sizeof(entry));
		kept++;
	}
	if (!ret)
		put_unaligned_le32(kept, out->data + offset);
	return ret;
}

static int voice_graph_parameter(struct voice_payload *out, const u8 *data,
				 u32 parameter, size_t bytes)
{
	size_t offset = out->size;
	u8 padding[8] = { };
	int ret;

	ret = voice_append(out, data, 16);
	if (ret)
		return ret;
	data += 16;
	switch (parameter) {
	case 0x08001002: /* APM module list */
		ret = voice_modules(out, data, bytes);
		break;
	case 0x08001003: /* APM module properties */
		ret = voice_objects(out, data, bytes, 8);
		break;
	case 0x08001004: /* APM data connections */
		ret = voice_connections(out, data, bytes);
		break;
	case 0x08001061: /* APM control links */
		ret = voice_objects(out, data, bytes, 20);
		break;
	default:
		ret = voice_append(out, data, bytes);
		break;
	}
	if (ret)
		return ret;
	bytes = out->size - offset - 16;
	put_unaligned_le32(bytes, out->data + offset + 8);
	return voice_append(out, padding, ALIGN(bytes, 8) - bytes);
}

static int voice_setting(struct voice_payload *out, const u8 *data,
			 u32 instance, u32 parameter, size_t block)
{
	u8 body[12] = { };
	int ret;

	if (voice_removed(instance))
		return 0;
	if (instance == VOICE_SINK) {
		switch (parameter) {
		case 0x0800106a: /* TDM lane mapping */
		case 0x0800113c: /* TDM clock configuration */
			return 0;
		case 0x08001017: /* Hardware endpoint media format */
			put_unaligned_le32(48000, body);
			put_unaligned_le16(24, body + 4);
			put_unaligned_le16(2, body + 6);
			put_unaligned_le32(1, body + 8);
			return voice_parameter(out, instance, parameter, body, sizeof(body));
		case 0x0800101b: /* Replace TDM with RXTX / RX0 / channels 0 and 1. */
			put_unaligned_le32(1, body);
			put_unaligned_le32(1, body + 4);
			put_unaligned_le32(3, body + 8);
			ret = voice_parameter(out, instance, 0x08001063, body, sizeof(body));
			if (ret)
				return ret;
			put_unaligned_le32(0, body);
			return voice_parameter(out, instance, 0x08001176, body, 4);
		}
	} else if (instance == VOICE_MFC && parameter == 0x08001024) {
		put_unaligned_le32(48000, body);
		put_unaligned_le16(24, body + 4);
		put_unaligned_le16(2, body + 6);
		put_unaligned_le16(1, body + 8);
		put_unaligned_le16(2, body + 10);
		return voice_parameter(out, instance, parameter, body, sizeof(body));
	}
	return voice_append(out, data, block);
}

int q6apm_voice_headphones_payload(const u8 *data, size_t size, bool graph,
				 u8 **result, size_t *result_size)
{
	struct voice_payload out = { .capacity = size + 32 };
	int ret = 0;

	*result = NULL;
	*result_size = 0;
	if (!size || size > 65536 || size % 8)
		return -EINVAL;
	out.data = kzalloc(out.capacity, GFP_KERNEL);
	if (!out.data)
		return -ENOMEM;
	while (size) {
		u32 instance, parameter, bytes;
		size_t block;

		ret = -EINVAL;
		if (size < 16)
			break;
		instance = get_unaligned_le32(data);
		parameter = get_unaligned_le32(data + 4);
		bytes = get_unaligned_le32(data + 8);
		if (get_unaligned_le32(data + 12) || bytes > size - 16)
			break;
		block = 16 + ALIGN((size_t)bytes, 8);
		if (block > size)
			break;
		if (graph)
			ret = voice_graph_parameter(&out, data, parameter, bytes);
		else
			ret = voice_setting(&out, data, instance, parameter, block);
		if (ret)
			break;
		data += block;
		size -= block;
	}
	if (!ret && graph && out.rewired != 3)
		ret = -EINVAL;
	if (ret) {
		kfree(out.data);
		return ret;
	}
	*result = out.data;
	*result_size = out.size;
	return 0;
}
