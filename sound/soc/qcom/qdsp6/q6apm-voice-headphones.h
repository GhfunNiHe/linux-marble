/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __Q6APM_VOICE_HEADPHONES_H__
#define __Q6APM_VOICE_HEADPHONES_H__

#include <linux/types.h>

int q6apm_voice_headphones_profile(const u8 *data, size_t size);
int q6apm_voice_headphones_payload(const u8 *data, size_t size, bool graph,
				 u8 **result, size_t *result_size);

#endif
