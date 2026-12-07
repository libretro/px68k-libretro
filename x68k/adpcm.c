/*
 *  ADPCM.C - ADPCM (OKI MSM6258V)
 */

#include <math.h>

#include "common.h"
#include "prop.h"
#include "pia.h"
#include "adpcm.h"
#include "dmac.h"

#define ADPCM_BufSize      96000
#define FM_IPSCALE         256L

#define INTERPOLATE(y, x)	\
	(((((((-y[0]+3*y[1]-3*y[2]+y[3]) * x + FM_IPSCALE/2) / FM_IPSCALE \
	+ 3 * (y[0]-2*y[1]+y[2])) * x + FM_IPSCALE/2) / FM_IPSCALE \
	- 2*y[0]-3*y[1]+6*y[2]-y[3]) * x + 3*FM_IPSCALE) / (6*FM_IPSCALE) + y[1])

/* Output gain in Q8 on top of the x16 that maps the 12-bit DAC range to 16
 * bits: 4096 is the unscaled output, set by ADPCM_SetVolume(). */
static int ADPCM_VolumeGain = 3277;   /* 100%: 0.8 of the unscaled output */
static const int32_t index_shift[8] = {
	-1, -1, -1, -1, 2, 4, 6, 8
};
static const int32_t index_table[58] = {
	0, 0,
	1, 2, 3, 4, 5, 6, 7, 8,
	9, 10, 11, 12, 13, 14, 15, 16,
	17, 18, 19, 20, 21, 22, 23, 24,
	25, 26,	27,	28, 29, 30,	31, 32,
	33, 34,	35, 36, 37, 38,	39, 40,
	41, 42,	43, 44, 45, 46,	47, 48,
	48, 48, 48, 48, 48, 48,	48, 48
};
static const int ADPCM_Clocks[8] = {
	93750, 125000, 187500, 125000, 46875, 62500, 93750, 62500 };
static int dif_table[49*16];
static int16_t ADPCM_BufR[ADPCM_BufSize];
static int16_t ADPCM_BufL[ADPCM_BufSize];
static uint8_t ADPCM_BufG[ADPCM_BufSize]; /* pan bits in effect when the entry was written */

static int32_t  ADPCM_WrPtr = 0;
static int32_t  ADPCM_RdPtr = 0;
static uint32_t ADPCM_SampleRate = 44100*12;
static uint32_t ADPCM_ClockRate = 7800*12;
static uint32_t ADPCM_Count = 0;
static int ADPCM_Step = 0;
static int ADPCM_Out = 0;
static uint8_t ADPCM_Playing = 0;
static uint8_t ADPCM_Clock = 0;
static int ADPCM_PreCounter = 0;
static int ADPCM_DifBuf = 0;

static int ADPCM_Pan = 0x00;
static int OldR = 0, OldL = 0;

/* ADPCM is decoded like XM6 2.06 ADPCM::Decode().  The decoder level leaks
 * away by 245/256 per nibble, so a DC offset, or the level left behind when
 * the data ends, dies out within a few milliseconds and no AC coupling stage
 * is needed.  ADPCM_Out mirrors the level and is what gets saved.
 * These values are derived from the decoded stream and are not saved. */
#define ADPCM_LEAK 245
static int Xm6Sample = 0;    /* leaky decoder level (XM6 adpcm.sample) */
static int Xm6Prev   = 0;    /* level the current nibble is faded from */
static int Xm6Cur    = 0;    /* level the current nibble is faded to */
static int32_t DacLast = 0;  /* last DAC value, held while no data arrives */
static uint8_t GateLast = 0;
static int Outs[8];
static int OutsIpR[4];
static int OutsIpL[4];

int ADPCM_StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] = 
	{
		/* TODO: Some of the vars might not be necessary */
		SFARRAY16(ADPCM_BufL, 96000),
		SFARRAY16(ADPCM_BufR, 96000),

		SFVAR(ADPCM_WrPtr),
		SFVAR(ADPCM_RdPtr),

		SFVAR(ADPCM_ClockRate),
		SFVAR(ADPCM_Count),

		SFVAR(ADPCM_Step),
		SFVAR(ADPCM_Out),
		SFVAR(ADPCM_Playing),
		SFVAR(ADPCM_Clock),
		SFVAR(ADPCM_PreCounter),
		SFVAR(ADPCM_DifBuf),

		SFVAR(ADPCM_Pan),
		SFVAR(OldR),
		SFVAR(OldL),
		SFARRAY32(Outs, 8),
		SFARRAY32(OutsIpR, 4),
		SFARRAY32(OutsIpL, 4),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "X68K_ADPC", false);

	/* Volume is a frontend setting, not emulated state. Reapply it after
	 * loading so the saved value cannot override the current core option. */
	if (load && ret)
	{
		ADPCM_SetVolume(Config.PCM_VOL);
		/* Resume from the saved decoder level. */
		DacLast = (int32_t)ADPCM_Out;
		GateLast = (uint8_t)(ADPCM_Pan & 3);
		Xm6Sample = Xm6Prev = Xm6Cur = ADPCM_Out;
	}

	return ret;
}


/* XM6 builds its difference table with integer shifts of the step size. */
static void ADPCM_InitTable(void)
{
	int step, n, base, diff;

	for (step=0; step<=48; step++)
	{
		base = (int)floor(16.0 * pow((double)1.1, (double)step));
		for (n=0; n<16; n++)
		{
			diff = 0;
			if ( n & 4 ) diff += base;
			if ( n & 2 ) diff += (base >> 1);
			if ( n & 1 ) diff += (base >> 2);
			diff += (base >> 3);
			if ( n & 8 ) diff = -diff;
			dif_table[step*16+n] = diff;
		}
	}
}

void FASTCALL ADPCM_PreUpdate(uint32_t clock)
{
	ADPCM_PreCounter += ((ADPCM_ClockRate/24)*clock);
	while ( ADPCM_PreCounter>=10000000L )
   {
		ADPCM_DifBuf -= ( (ADPCM_SampleRate*400)/ADPCM_ClockRate );
		if ( ADPCM_DifBuf<=0 )
      {
			ADPCM_DifBuf = 0;
			DMA_Exec(3);
		}
		ADPCM_PreCounter -= 10000000L;
	}
}

static void ADPCM_WriteOne(uint8_t val, int valid);

/* XM6 keeps decoding the filler byte 0x80 whenever no data arrives, which
 * lets the level fade to zero.  Do the same, but only once the DMA has really
 * stopped delivering, and not once the level has settled at zero. */
static INLINE int ADPCM_NeedsIdle(void)
{
   if ( ADPCM_Playing && (DMA[3].CSR & 0x08) )
      return 0;
   if ( Xm6Sample >= -1 && Xm6Sample <= 1 && Xm6Cur == 0 )
      return 0;
   return 1;
}

/* Next stereo output sample: the DAC level, then the pan gate. */
static INLINE void ADPCM_Fetch(int32_t *outl, int32_t *outr)
{
   int32_t dac;
   uint8_t gate;

   if ( ADPCM_WrPtr==ADPCM_RdPtr && ADPCM_NeedsIdle() )
   {
      ADPCM_WriteOne(0x00, 0);
      ADPCM_WriteOne(0x08, 0);
   }
   if ( ADPCM_WrPtr!=ADPCM_RdPtr )
   {
      dac  = ADPCM_BufR[ADPCM_RdPtr];
      gate = ADPCM_BufG[ADPCM_RdPtr];
      ADPCM_RdPtr++;
      if ( ADPCM_RdPtr>=ADPCM_BufSize )
         ADPCM_RdPtr = 0;
      DacLast  = dac;
      GateLast = gate;
   }
   else
   {
      /* Nothing queued: the DAC holds its level, the pan switch acts at once. */
      dac  = DacLast;
      gate = (uint8_t)(ADPCM_Pan & 3);
   }
   *outl = (gate & 1) ? 0 : dac;
   *outr = (gate & 2) ? 0 : dac;
   OldL = (int)*outl;
   OldR = (int)*outr;
}

void ADPCM_Update(int32_t *buffer, size_t length, uint8_t *pbsp, uint8_t *pbep)
{
	int outs;
	int32_t outl, outr;

	if ( length<=0 ) return;

   if ( Config.Sound_LPF )
   {
      while ( length )
      {
         int32_t tmpl, tmpr;
         if ((uint8_t *)buffer >= pbep)
            buffer = (int32_t *)pbsp;

         if ( (ADPCM_WrPtr==ADPCM_RdPtr)&&(!(DMA[3].CCR&0x40)) )
            DMA_Exec(3);
         ADPCM_Fetch(&outl, &outr);

         outr       = (int32_t)(((int64_t)outr * 40 * ADPCM_VolumeGain) >> 8);
         outs       = (int32_t)(((int64_t)outr + Outs[3]*2LL + Outs[2] +
                                  Outs[1]*157LL - Outs[0]*61LL) >> 8);
         Outs[2]    = Outs[3];
         Outs[3]    = outr;
         Outs[0]    = Outs[1];
         Outs[1]    = outs;

         OutsIpR[0] = OutsIpR[1];
         OutsIpR[1] = OutsIpR[2];
         OutsIpR[2] = OutsIpR[3];
         OutsIpR[3] = outs;

         outl       = (int32_t)(((int64_t)outl * 40 * ADPCM_VolumeGain) >> 8);
         outs       = (int32_t)(((int64_t)outl + Outs[7]*2LL + Outs[6] +
                                  Outs[5]*157LL - Outs[4]*61LL) >> 8);
         Outs[6]    = Outs[7];
         Outs[7]    = outl;
         Outs[4]    = Outs[5];
         Outs[5]    = outs;

         OutsIpL[0] = OutsIpL[1];
         OutsIpL[1] = OutsIpL[2];
         OutsIpL[2] = OutsIpL[3];
         OutsIpL[3] = outs;

         tmpr = INTERPOLATE(OutsIpR, 0);
         *(buffer++) = (int32_t)tmpr;
         tmpl = INTERPOLATE(OutsIpL, 0);
         *(buffer++) = (int32_t)tmpl;
         length--;
      }
   }
   else
   {
      while ( length )
      {
         int32_t tmpl, tmpr;
         if ((uint8_t *)buffer >= pbep)
            buffer = (int32_t *)pbsp;

         if ( (ADPCM_WrPtr==ADPCM_RdPtr)&&(!(DMA[3].CCR&0x40)) )
            DMA_Exec(3);
         ADPCM_Fetch(&outl, &outr);

         outs       = (int)(((int64_t)outr * ADPCM_VolumeGain) >> 8);

         OutsIpR[0] = OutsIpR[1];
         OutsIpR[1] = OutsIpR[2];
         OutsIpR[2] = OutsIpR[3];
         OutsIpR[3] = outs;

         outs       = (int)(((int64_t)outl * ADPCM_VolumeGain) >> 8);

         OutsIpL[0] = OutsIpL[1];
         OutsIpL[1] = OutsIpL[2];
         OutsIpL[2] = OutsIpL[3];
         OutsIpL[3] = outs;

         tmpr = INTERPOLATE(OutsIpR, 0);
         *(buffer++) = (int32_t)tmpr;
         tmpl = INTERPOLATE(OutsIpL, 0);
         *(buffer++) = (int32_t)tmpl;
         length--;
      }
   }

	ADPCM_DifBuf = ADPCM_WrPtr-ADPCM_RdPtr;
	if ( ADPCM_DifBuf<0 )
      ADPCM_DifBuf += ADPCM_BufSize;
}

/* One nibble, decoded like XM6 2.06 ADPCM::Decode(): leaky decoder, no
 * clamp, "beep" removal near zero, and a linear fade from the previous level
 * to the new one over the nibble.  valid is 0 for the 0x80 filler. */
static void ADPCM_WriteOne(uint8_t val, int valid)
{
   int sample, store;

   sample = dif_table[(ADPCM_Step << 4) + val];
   ADPCM_Step += index_shift[val & 0x07];
   ADPCM_Step  = index_table[ADPCM_Step + 1];

   store      = ((sample << 8) + (Xm6Sample * ADPCM_LEAK)) >> 8;
   Xm6Prev    = Xm6Sample;
   Xm6Sample  = store;

   if ( !valid )
   {
      if ( Xm6Sample < 0 ) Xm6Sample++;
      if ( Xm6Sample > 0 ) Xm6Sample--;
   }
   if ( Xm6Sample == 0 || Xm6Sample == -1 || Xm6Sample == 1 )
      store = 0;

   Xm6Cur = store;
   ADPCM_Out = Xm6Sample;

   while ( ADPCM_SampleRate>ADPCM_Count ) {
      int64_t pos = (int64_t)ADPCM_Count + ADPCM_ClockRate;
      int tmp;

      if ( pos>(int64_t)ADPCM_SampleRate ) pos = ADPCM_SampleRate;
      tmp = Xm6Prev + (int)(((int64_t)(Xm6Cur-Xm6Prev) * pos) / (int64_t)ADPCM_SampleRate);
      if ( tmp>32767 ) tmp = 32767; else if ( tmp<-32768 ) tmp = -32768;
      ADPCM_BufR[ADPCM_WrPtr] = (int16_t)tmp;
      ADPCM_BufL[ADPCM_WrPtr] = (int16_t)tmp;
      ADPCM_BufG[ADPCM_WrPtr++] = (uint8_t)(ADPCM_Pan & 3);
      if ( ADPCM_WrPtr>=ADPCM_BufSize ) ADPCM_WrPtr = 0;
      ADPCM_Count += ADPCM_ClockRate;
   }
   ADPCM_Count -= ADPCM_SampleRate;
}

/* True while the ADPCM chip is running. The chip only raises its DMA request
 * (DRQ) while playing, so DMAC channel 3 must not transfer before that. */
int ADPCM_IsPlaying(void)
{
	return ADPCM_Playing ? 1 : 0;
}

void FASTCALL ADPCM_Write(uint32_t adr, uint8_t data)
{
	if ( adr==0xe92001 )
   {
      if ( data&1 )
         ADPCM_Playing = 0;
      else if ( data&2 )
      {
         /* XM6 restarts the step index on every play command. */
         ADPCM_Step    = 0;
         ADPCM_Playing = 1;
      }
   }
   else if ( adr==0xe92003 )
   {
		if ( ADPCM_Playing )
      {
         ADPCM_WriteOne((uint8_t)(data & 15), 1);
         ADPCM_WriteOne((uint8_t)((data >> 4) & 15), 1);
      }
	}
}

uint8_t FASTCALL ADPCM_Read(uint32_t adr)
{
	if ( adr==0xe92001 )
		return ((ADPCM_Playing)?0xc0:0x40);
	return 0x00;
}

/* Volume in percent.  100 is the default level and corresponds to 0.8 of the
 * unscaled output (the 12-bit DAC range mapped to the full 16-bit range).  Up
 * to 100 the gain is linear, from 100 to 200 it rises evenly in dB up to 3.0
 * times the unscaled output.  Loud passages are then compressed by the final
 * limiter. */
#define ADPCM_GAIN_AT_100 0.8
#define ADPCM_GAIN_AT_200 3.0

void ADPCM_SetVolume(int percent)
{
	double gain;

	if ( percent<0 ) percent = 0;
	if ( percent>200 ) percent = 200;
	if ( percent<=100 )
		gain = ADPCM_GAIN_AT_100 * (double)percent / 100.0;
	else
		gain = ADPCM_GAIN_AT_100 * pow(ADPCM_GAIN_AT_200 / ADPCM_GAIN_AT_100, (double)(percent-100) / 100.0);
	ADPCM_VolumeGain = (int)(gain * 16.0 * 256.0 + 0.5);
}

void ADPCM_SetPan(int n)
{
	if ( (ADPCM_Pan&0x0c)!=(n&0x0c) )
   {
		ADPCM_Count     = 0;
		ADPCM_Clock     = (ADPCM_Clock&4)|((n>>2)&3);
		ADPCM_ClockRate = ADPCM_Clocks[ADPCM_Clock];
	}
	ADPCM_Pan = n;
}

void ADPCM_SetClock(int n)
{
	if ( (ADPCM_Clock&4)!=n )
   {
		ADPCM_Count     = 0;
		ADPCM_Clock     = n | ((ADPCM_Pan>>2)&3);
		ADPCM_ClockRate = ADPCM_Clocks[ADPCM_Clock];
	}
}

void ADPCM_Init(void)
{
	ADPCM_WrPtr      = 0;
	ADPCM_RdPtr      = 0;
	ADPCM_Out        = 0;
	Xm6Sample        = Xm6Prev = Xm6Cur = 0;
	ADPCM_Step       = 0;
	ADPCM_Playing    = 0;
	ADPCM_SampleRate = (44100 * 12);
	ADPCM_PreCounter = 0;
	memset(Outs, 0, sizeof(Outs));
	OutsIpR[0] = OutsIpR[1] = OutsIpR[2] = OutsIpR[3] = 0;
	OutsIpL[0] = OutsIpL[1] = OutsIpL[2] = OutsIpL[3] = 0;
	OldL = OldR = 0;
	DacLast = 0;
	GateLast = 0;

	ADPCM_SetPan(0x0b);
	ADPCM_InitTable();
}
