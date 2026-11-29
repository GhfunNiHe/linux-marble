/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __Q6APM_VOICE_BACKEND_H__
#define __Q6APM_VOICE_BACKEND_H__

#include <sound/soc.h>

#define Q6APM_VOICE_RX_LINK "Marble Voice Playback"
#define Q6APM_VOICE_TX_LINK "Marble Voice Capture"
#define Q6APM_VOICE_HEADPHONES_LINK "Marble Voice Headphones"

enum q6apm_voice_route {
	Q6APM_VOICE_ROUTE_HANDSET,
	Q6APM_VOICE_ROUTE_HEADPHONES,
	Q6APM_VOICE_ROUTE_COUNT,
};

static inline bool q6apm_voice_backend_link(const struct snd_soc_pcm_runtime *rtd)
{
	return !strcmp(rtd->dai_link->name, Q6APM_VOICE_RX_LINK) ||
		!strcmp(rtd->dai_link->name, Q6APM_VOICE_TX_LINK) ||
		!strcmp(rtd->dai_link->name, Q6APM_VOICE_HEADPHONES_LINK);
}

int q6apm_voice_backend_open(struct snd_soc_component *component, unsigned int graph,
			     enum q6apm_voice_route route,
			     struct snd_pcm_substream **stream);
void q6apm_voice_backend_close(struct snd_pcm_substream **stream);

#endif
