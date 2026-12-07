/* 
 * Copyright (c) 2003 NONAKA Kimihiro
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include        <stdint.h>
#include        <math.h>
#include	"common.h"
#include	"dswin.h"
#include	"prop.h"
#include	"adpcm.h"
#include	"mercury.h"
#include	"fmg_wrap.h"

#define PCMBUF_SIZE 2*2*48000

static uint8_t pcmbuffer[PCMBUF_SIZE];
/* Stereo signed 16-bit PCM; occupancy is counted in frames. */
#define PCM_CAPACITY (PCMBUF_SIZE / 4)
/* ADPCM and OPM accumulate here before a single 16-bit conversion. */
static int32_t mixbuffer[PCM_CAPACITY * 2];
static int32_t opmbuffer[PCM_CAPACITY * 2];

/* Optional low-pass filter on the OPM output only: second order Butterworth
 * (12 dB per octave) with the cutoff chosen by the px68k_opm_lpf option. */
static int    opm_lpf_hz = 0;
static double opm_lpf_b0, opm_lpf_b1, opm_lpf_b2, opm_lpf_a1, opm_lpf_a2;
static double opm_lpf_z[2][2];

static void opm_lpf_setup(int hz)
{
   double k, norm;

   opm_lpf_hz = hz;
   memset(opm_lpf_z, 0, sizeof(opm_lpf_z));
   if (hz <= 0)
      return;
   k          = tan(3.14159265358979323846 * (double)hz / 44100.0);
   norm       = 1.0 / (1.0 + 1.41421356237309505 * k + k * k);
   opm_lpf_b0 = k * k * norm;
   opm_lpf_b1 = 2.0 * opm_lpf_b0;
   opm_lpf_b2 = opm_lpf_b0;
   opm_lpf_a1 = 2.0 * (k * k - 1.0) * norm;
   opm_lpf_a2 = (1.0 - 1.41421356237309505 * k + k * k) * norm;
}

static int32_t opm_lpf_run(int ch, int32_t x)
{
   double y = opm_lpf_b0 * (double)x + opm_lpf_z[ch][0];

   opm_lpf_z[ch][0] = opm_lpf_b1 * (double)x - opm_lpf_a1 * y + opm_lpf_z[ch][1];
   opm_lpf_z[ch][1] = opm_lpf_b2 * (double)x - opm_lpf_a2 * y;
   return (int32_t)(y < 0.0 ? y - 0.5 : y + 0.5);
}
static int pcm_read = 0, pcm_write = 0, pcm_count = 0;
static int32_t snd_precounter = 0;

/* Smoothly compress peaks from the combined ADPCM + OPM signal. The two
 * generators retain their own gain; only their combined peak is limited. */
static int16_t audio_soft_limit(int32_t sample)
{
   const int64_t threshold = 30000;
   const int64_t knee = 2767;
   int64_t magnitude = (sample < 0) ? -(int64_t)sample : (int64_t)sample;
   int sign = (sample < 0) ? -1 : 1;

   if (magnitude > threshold)
   {
      int64_t excess = magnitude - threshold;
      magnitude = threshold + (excess * knee) / (knee + excess);
   }
   if (magnitude > 32767) magnitude = 32767;
   return (int16_t)(sign * magnitude);
}

uint8_t *pbsp = pcmbuffer;
uint8_t *pbrp = pcmbuffer, *pbwp = pcmbuffer;
uint8_t *pbep = &pcmbuffer[PCMBUF_SIZE];

/* Audio is produced from emulated time and handed to the frontend once per
 * frame, in exactly the amount that frame produced (see retro_run), so no
 * cushion of pre-queued silence is needed. */
#define AUDIO_CUSHION_FRAMES 0

void audio_buffer_reset(void)
{
   pcm_read = 0;
   pcm_write = pcm_count = AUDIO_CUSHION_FRAMES;
   pbrp = pbsp;
   pbwp = pbsp + pcm_write * 4;
   memset(pcmbuffer, 0, sizeof(pcmbuffer));
}

int dswin_StateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] = { SFVAR(snd_precounter), SFEND };
   int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs,
                                 "X68K_DSND", false);
   if (load && ret)
   {
      audio_buffer_reset();
      opm_lpf_setup(Config.OPM_LPF);
   }
   return ret;
}

void DSound_Play(void)
{
	ADPCM_SetVolume(Config.PCM_VOL);
	OPM_SetVolume(Config.OPM_VOL);
}

void DSound_Stop(void)
{
	ADPCM_SetVolume(0);
	OPM_SetVolume(0);
}

/* The synthesizers accept a wrapping buffer. Never hand them more than
 * the contiguous writable span, and never overwrite unread PCM. */
static void sound_send(int length)
{
   while (length > 0)
   {
      int n = PCM_CAPACITY - pcm_write;
      int free_frames = PCM_CAPACITY - pcm_count;
      if (n > length) n = length;
      if (n > free_frames) n = free_frames;
      if (n == 0)
      {
         /* Preserve emulator time when producer outruns consumer. */
         int drop = length;
         if (drop > pcm_count) drop = pcm_count;
         pcm_read = (pcm_read + drop) % PCM_CAPACITY;
         pcm_count -= drop;
         pbrp = pbsp + pcm_read * 4;
         continue;
      }
      {
         int i;
         int16_t *out = (int16_t *)(pbsp + pcm_write * 4);
         uint8_t *mix_start = (uint8_t *)mixbuffer;
         uint8_t *mix_end = (uint8_t *)(mixbuffer + PCM_CAPACITY * 2);
         memset(mixbuffer, 0, (size_t)n * 2 * sizeof(mixbuffer[0]));
         ADPCM_Update(mixbuffer, (size_t)n, mix_start, mix_end);
         if (Config.OPM_LPF != opm_lpf_hz)
            opm_lpf_setup(Config.OPM_LPF);
         if (opm_lpf_hz > 0)
         {
            uint8_t *opm_start = (uint8_t *)opmbuffer;
            uint8_t *opm_end   = (uint8_t *)(opmbuffer + PCM_CAPACITY * 2);

            memset(opmbuffer, 0, (size_t)n * 2 * sizeof(opmbuffer[0]));
            OPM_Update(opmbuffer, n, opm_start, opm_end);
            for (i = 0; i < n * 2; i++)
               mixbuffer[i] += opm_lpf_run(i & 1, opmbuffer[i]);
         }
         else
            OPM_Update(mixbuffer, n, mix_start, mix_end);
         for (i = 0; i < n * 2; i++)
         {
            out[i] = audio_soft_limit(mixbuffer[i]);
         }
      }
      pcm_write = (pcm_write + n) % PCM_CAPACITY;
      pcm_count += n;
      pbwp = pbsp + pcm_write * 4;
      length -= n;
   }
}

void DSound_Send0(int32_t clock)
{
   int length = 0;
   snd_precounter += (44100 * clock);
   while (snd_precounter >= 10000000L)
   {
      length++;
      snd_precounter -= 10000000L;
   }
   if (length > 0) sound_send(length);
}

int audio_samples_avail(void)
{
   return pcm_count;
}

void audio_samples_discard(int discard)
{
   if (discard <= 0) return;
   if (discard > pcm_count) discard = pcm_count;
   pcm_read = (pcm_read + discard) % PCM_CAPACITY;
   pcm_count -= discard;
   pbrp = pbsp + pcm_read * 4;
}

void raudio_callback(void *userdata, unsigned char *stream, int len)
{
   uint8_t *out = (uint8_t *)userdata;
   int frames, n;
   (void)stream;
   if (!out || len <= 0) return;
   /* Callers supply stereo frames. Handle any malformed byte remainder. */
   frames = len / 4;
   while (frames > 0)
   {
      /* Never advance synthesizers to satisfy frontend demand.
       * Only emulated CPU time may produce sound. Missing audio is silence. */
      if (pcm_count == 0)
         break;
      n = PCM_CAPACITY - pcm_read;
      if (n > pcm_count) n = pcm_count;
      if (n > frames) n = frames;
      if (n <= 0) break;
      memcpy(out, pbsp + pcm_read * 4, n * 4);
      out += n * 4;
      audio_samples_discard(n);
      frames -= n;
   }
   if (frames > 0) memset(out, 0, frames * 4);
   if (len & 3) memset((uint8_t *)userdata + (len & ~3), 0, len & 3);
}
