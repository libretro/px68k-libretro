/*
 *  FDC.C - Floppy Disk Controller (uPD72065)
 *  ToDo: Review of unimplemented commands, suspicious parts (numerous), review of the link with DMAC
 *    The error handling in D88 should have gotten better... but it's also messy...
 */

#include "fdc.h"
#include "fdd.h"
#include "ioc.h"
#include "irqh.h"
#include "dmac.h"
#include "m68000.h"
#include "../libretro/dosio.h"
#include "winx68k.h"

static const uint8_t CMD_TABLE[32] = {0, 0, 8, 2, 1, 8, 8, 1, 0, 8, 1, 0, 8, 5, 0, 2,
                                   0, 8, 0, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 8, 0, 0};
static const uint8_t DAT_TABLE[32] = {0, 0, 7, 0, 1, 7, 7, 0, 2, 7, 7, 0, 7, 7, 0, 0,
                                   0, 7, 0, 0, 1, 0, 0, 0, 0, 7, 0, 0, 0, 7, 0, 0};

/*  Params for Read / ReadDel / ReadDiag / Write / WriteDel / ScanEq / ScanLEq / ScanHEq  */
typedef struct {
	uint8_t cmd;
	uint8_t us;
	uint8_t c;
	uint8_t h;
	uint8_t r;
	uint8_t n;
	uint8_t eot;
	uint8_t gsl;
	uint8_t dtl;
} FDCPRM0;

/*  Params for ReadID / Seek / SenseDevStat */
typedef struct {
	uint8_t cmd;
	uint8_t us;
	uint8_t n;
} FDCPRM1;

/*  Params for WriteID  */
typedef struct {
	uint8_t cmd;
	uint8_t us;
	uint8_t n;
	uint8_t sc;
	uint8_t gap;
	uint8_t d;
} FDCPRM2;


/*  Response for many commands  */
typedef struct {
	uint8_t st0;
	uint8_t st1;
	uint8_t st2;
	uint8_t c;
	uint8_t h;
	uint8_t r;
	uint8_t n;
} FDCRSP;


typedef struct {
	int cmd;

	int cyl;
	int drv;
	int ready;
	int ctrl;
	int wexec;

	int rdptr;
	int wrptr;
	int rdnum;
	int wrnum;
	int bufnum;
	int st0;
	int st1;
	int st2;
	int sipend;
	uint8_t RspBuf[10];
	uint8_t PrmBuf[10];
	uint8_t DataBuf[0x8000];
	uint8_t ScanBuf[0x8000];
} FDC;

static FDC fdc;

/*
 *   Floppy timing model
 *
 *   The controller itself executes commands instantly.  To make the time a
 *   floppy operation takes independent of the CPU Speed option, completion
 *   is held back by a delay counted in hardware clock units (10 MHz, the very
 *   same units MFP_Timer() receives, so it is not scaled by the CPU speed).
 *   The disk is modelled as a 360 rpm 2HD medium that keeps turning; a
 *   sector can only be read once it has passed under the head.
 *   'speed' divides every delay (the disk "turns" faster): 0 = no timing at
 *   all (legacy behaviour), 1 = real, 2/4/8 = accelerated.
 */
#define FDC_TICKS_PER_MS  10000      /* 10 MHz hardware clock units */
#define FDC_REV_TICKS     1666667    /* one revolution at 360 rpm */
#define FDC_RAW_BYTES     10416      /* raw MFM bytes per revolution at 500 kbps */
#define FDC_SECT_OVERHEAD 280        /* ID field, gaps and sync per sector */
#define FDC_SETTLE_MS     15         /* head settling time after a seek */

enum { FDCD_NONE = 0, FDCD_DATA = 1, FDCD_SEEKINT = 2, FDCD_IDINT = 3 };

typedef struct {
	int      speed;    /* 0: instant (no timing), else divisor 1/2/4/8 */
	int      delay;    /* remaining ticks of the operation in progress */
	int      kind;     /* FDCD_* */
	int      si_st0;   /* ST0 reported when a pending seek completes */
	int      srt;      /* step rate in ms, from the Specify command */
	uint32_t now;      /* free running hardware tick counter */
	int      seekdrv;  /* drive that is seeking (MSR busy bit) */
	int      last_trk; /* track and sector of the previous read, to */
	int      last_r;   /*   tell a sequential continuation from a  */
	uint32_t last_end; /*   new access (which waits for the sector) */
} FDCT;

static FDCT fdct = { 1, 0, 0, 0, 3, 0, 0, -1, 0, 0 };

int FDC_StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] = 
	{
		SFVAR(fdc.cmd),

		SFVAR(fdc.cyl),
		SFVAR(fdc.drv),
		SFVAR(fdc.ready),
		SFVAR(fdc.ctrl),
		SFVAR(fdc.wexec),

		SFVAR(fdc.rdptr),
		SFVAR(fdc.wrptr),
		SFVAR(fdc.rdnum),
		SFVAR(fdc.wrnum),
		SFVAR(fdc.bufnum),
		SFVAR(fdc.st0),
		SFVAR(fdc.st1),
		SFVAR(fdc.st2),
		SFVAR(fdc.sipend),

		SFARRAY(fdc.RspBuf, 10),
		SFARRAY(fdc.PrmBuf, 10),
		SFARRAY(fdc.DataBuf, 0x8000),
		SFARRAY(fdc.ScanBuf, 0x8000),

		SFEND
	};

	SFORMAT TimingRegs[] =
	{
		SFVAR(fdct.delay),
		SFVAR(fdct.kind),
		SFVAR(fdct.si_st0),
		SFVAR(fdct.srt),
		SFVAR(fdct.now),
		SFVAR(fdct.seekdrv),
		SFVAR(fdct.last_trk),
		SFVAR(fdct.last_r),
		SFVAR(fdct.last_end),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "X68K_FDC", false);

	/* Added later: states written before it simply carry no timing section. */
	if ( load ) {
		fdct.delay = 0;
		fdct.kind  = FDCD_NONE;
	}
	ret &= PX68KSS_StateAction(sm, load, data_only, TimingRegs, "X68K_FDCT", true);

	return ret;
}


#define US(p) (p->us&3)
#define HD(p) ((p->us>>2)&1)
#define SK(p) ((p->us>>5)&1)
#define MF(p) ((p->us>>6)&1)
#define MT(p) ((p->us>>7)&1)

uint32_t FASTCALL FDC_Int(uint8_t irq)
{
	IRQH_IRQCallBack(irq);
	if (irq==1)
		return ((uint32_t)IOC_IntVect);
	return -1;
}

void FDC_Init(void)
{
	memset(&fdc, 0, sizeof(FDC));
	fdct.delay  = 0;
	fdct.kind   = FDCD_NONE;
	fdct.si_st0 = 0;
	fdct.srt    = 3;
	fdct.now    = 0;
	fdct.seekdrv  = 0;
	fdct.last_trk = -1;
	fdct.last_r   = 0;
	fdct.last_end = 0;
}


void FDC_SetForceReady(int n)
{
	fdc.ready = n;
}


static void FDC_SetInt(void)
{
	IOC_IntStat |= 0x80;
	if ( IOC_IntStat&4 ) IRQH_Int(1, &FDC_Int);
}


void FDC_SetSpeed(int speed)
{
	fdct.speed = (speed > 0) ? speed : 0;
}


/* Operation in progress that keeps the data register unavailable. */
static int FDC_DataBusy(void)
{
	return ((fdct.delay > 0) && (fdct.kind == FDCD_DATA)) ? 1 : 0;
}


/* The delayed part of a Seek / Recalibrate / ReadID has elapsed. */
static void FDC_Expire(void)
{
	int kind = fdct.kind;
	fdct.delay = 0;
	fdct.kind  = FDCD_NONE;
	if ( kind == FDCD_SEEKINT ) {
		fdc.sipend = 1;
		fdc.st0    = fdct.si_st0;
		FDC_SetInt();
	} else if ( kind == FDCD_IDINT ) {
		FDC_SetInt();
	}
}


/* Advance the model by 'ticks' hardware clock units. */
void FDC_Tick(int ticks)
{
	fdct.now += (uint32_t)ticks;
	if ( fdct.delay > 0 ) {
		fdct.delay -= ticks;
		if ( fdct.delay <= 0 ) FDC_Expire();
	}
}


static int FDC_ScaleTicks(double ticks)
{
	double t = ticks / (double)fdct.speed;
	return (t < 1.0) ? 1 : (int)t;
}


/* Time until sector r (size code n) has completely passed under the head. */
static int FDC_SectorTicks(int trk, int r, int n)
{
	double rev   = (double)FDC_REV_TICKS / (double)fdct.speed;
	double sect  = rev * (double)((128 << n) + FDC_SECT_OVERHEAD) / (double)FDC_RAW_BYTES;
	double start = (double)((r > 0) ? (r - 1) : 0) * sect;
	double pos;
	double wait;
	int    q;
	int    ticks;

	q     = (int)(start / rev);
	start = start - (double)q * rev;
	q     = (int)((double)fdct.now / rev);
	pos   = (double)fdct.now - (double)q * rev;
	wait  = (start >= pos) ? (start - pos) : (rev - pos + start);

	/* The sector right after the one just read, asked for promptly, is
	 * simply the next one passing under the head: a real controller keeps
	 * streaming a track, so no revolution is lost to command latency. */
	if ( (trk == fdct.last_trk) && (r == fdct.last_r + 1)
	  && ((double)(fdct.now - fdct.last_end) <= sect) )
		wait = 0.0;

	ticks = (int)(wait + sect) + 1;
	fdct.last_trk = trk;
	fdct.last_r   = r;
	fdct.last_end = fdct.now + (uint32_t)ticks;
	return ticks;
}


static int FDC_SeekTicks(int from, int to)
{
	int steps = (to > from) ? (to - from) : (from - to);
	double ms = (double)steps * (double)fdct.srt;
	if ( steps ) ms += (double)FDC_SETTLE_MS;
	else ms = 1.0;
	return FDC_ScaleTicks(ms * (double)FDC_TICKS_PER_MS);
}


/* Seek / Recalibrate finished from the controller's point of view. */
static void FDC_SeekDone(int ticks)
{
	if ( fdct.speed && (ticks > 0) ) {
		fdct.si_st0  = fdc.st0;
		fdct.seekdrv = fdc.drv & 3;
		fdc.sipend   = 0;
		fdct.kind   = FDCD_SEEKINT;
		fdct.delay  = ticks;
	} else {
		fdc.sipend = 1;
		FDC_SetInt();
	}
}


/*
 *   End of Execution Phase
 */
static void FDC_EPhaseEnd(void)
{
	FDCID id;
	FDCRSP* rsp = (FDCRSP*)fdc.RspBuf;
	FDD_GetCurrentID(fdc.drv, &id);
	rsp->c = id.c;
	rsp->h = id.h;
	rsp->r = id.r;
	rsp->n = id.n;
	rsp->st0 = fdc.st0;
	rsp->st1 = fdc.st1;
	rsp->st2 = fdc.st2;
	fdc.bufnum = 0;
	fdc.rdptr = 0;
	fdc.wexec = 0;
	FDC_SetInt();
}


int FDC_IsDataReady(void)
{
	return ((fdc.bufnum)&&(!FDC_DataBusy()))?1:0;
}


/*
 * Terminal count from DMAC channel 0 (its DONE line is wired to the FDC's TC
 * input). A real FDC stops at the end of the sector being transferred when TC
 * is asserted, instead of running on to EOT. Drivers such as ALLEX DOS always
 * send EOT=8 and rely on TC to stop after the requested number of sectors.
 * By now the last byte has been moved, so the model has already primed the next
 * sector: drop it and end the execution phase (result phase + interrupt).
 */
void FDC_DMATerminalCount(void)
{
	if ( !fdc.bufnum ) return;
	if ( (fdc.cmd==6)||(fdc.cmd==12)||(fdc.cmd==2) ) {	/* ReadData, ReadDeletedData, ReadDiagnostic */
		fdct.delay = 0;
		fdct.kind  = FDCD_NONE;
		fdc.rdptr  = 0;
		FDC_EPhaseEnd();
	} else if ( ((fdc.cmd==5)||(fdc.cmd==9)) && (fdc.wrptr==0) ) {
		FDC_EPhaseEnd();
	}
}



static void FDC_ExecCmd(void)
{
	FDCPRM0* prm0 = (FDCPRM0*)fdc.PrmBuf;
	FDCPRM1* prm1 = (FDCPRM1*)fdc.PrmBuf;
	FDCPRM2* prm2 = (FDCPRM2*)fdc.PrmBuf;
	FDCRSP* rsp   = (FDCRSP*)fdc.RspBuf;
	FDCID id;
	int ret;
	int tk;

	/* A new command overrides a seek / ReadID that is still being timed
	 * (Sense Interrupt/Device Status may poll while it runs). */
	if ( (fdct.delay > 0) && (fdct.kind >= FDCD_SEEKINT) && (fdc.cmd != 8) && (fdc.cmd != 4) )
		FDC_Expire();

	switch ( fdc.cmd ) {
	case 2:		/* ReadDiagnostic */
		fdc.st0 = prm1->us&7;
		if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) {
			if ( !FDD_Seek(fdc.drv, (fdc.cyl<<1)+HD(prm0), &id) ) {
				fdc.st0 |= 0x40;
				fdc.st1 |= 0x04;
			} else {
				FDCID retid;
				id.c = prm0->c;
				id.h = prm0->h;
				id.r = prm0->r;
				id.n = prm0->n;
				ret = FDD_ReadDiag(fdc.drv, &id, &retid, fdc.DataBuf);
				if ( !ret ) {
					fdc.st0 |= 0x40;
					fdc.st1 |= 0x04;
				} else {
					fdc.bufnum = (retid.n)?(128<<prm0->n):(prm0->dtl);
					if ( memcmp(&id, &retid, sizeof(FDCID)) ) fdc.st1 |= 0x24;
					if ( ret&2 )    fdc.st2 |= 0x40;
					if ( ret&0x0c )	fdc.st1 |= 0x20;
					if ( ret&0x08 )	fdc.st2 |= 0x20;
					if ( ret&0x10 )	fdc.st2 |= 0x01;
				}
			}
		} else {
			fdc.st0 |= 0x48;
		}
		if ( fdc.st0&0x40 ) FDC_EPhaseEnd();
		break;
	case 3:		/* Specify */
		/* Step rate (8 MHz clock): (16 - SRT) ms */
		fdct.srt = 16 - ((fdc.PrmBuf[1] >> 4) & 15);
		break;
	case 4:		/* SenseDeviceStatus */
		fdc.st0 = prm1->us&7;
		rsp->st0 = fdc.st0;
		if ( !fdc.cyl )                            rsp->st0 |= 0x10;
		if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) rsp->st0 |= 0x20;
		if ( FDD_IsReadOnly(fdc.drv) )             rsp->st0 |= 0x40;
		break;
	case 5:		/* WriteData */
	case 9:		/* WriteDeletedData */
		fdc.st0 = prm1->us&7;
		if ( FDD_IsReadOnly(fdc.drv) ) {
			fdc.st0 |= 0x40;
			fdc.st1 |= 0x02;
		} else if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) {
			if ( !FDD_Seek(fdc.drv, (fdc.cyl<<1)+HD(prm0), &id) ) {
				fdc.st0 |= 0x40;
				fdc.st1 |= 0x04;
			} else {
				fdc.bufnum = (prm0->n)?(128<<prm0->n):(prm0->dtl);
				fdc.wexec = 1;
			}
		} else {
			fdc.st0 |= 0x48;
		}
		if ( fdc.st0&0x40 ) FDC_EPhaseEnd();
		break;
	case 6:		/* ReadData */
	case 12:	/* ReadDeletedData */
	case 17:	/* ScanEqual */
	case 25:	/* ScanLowOrEqual */
	case 29:	/* ScanHighOrEqual */
		fdc.st0 = prm1->us&7;
		if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) {
			if ( !FDD_Seek(fdc.drv, (fdc.cyl<<1)+HD(prm0), &id) ) {
				fdc.st0 |= 0x40;
				fdc.st1 |= 0x04;
			} else {
				id.c = prm0->c;
				id.h = prm0->h;
				id.r = prm0->r;
				id.n = prm0->n;
				if ( (fdc.cmd==6)||(fdc.cmd==12) )
					ret = FDD_Read(fdc.drv, &id, fdc.DataBuf);
				else
					ret = FDD_Read(fdc.drv, &id, fdc.ScanBuf);
				if ( !ret ) {
					fdc.st0 |= 0x40;
					fdc.st1 |= 0x04;
				} else {
					fdc.bufnum = (prm0->n)?(128<<prm0->n):(prm0->dtl);
					if ( (fdc.cmd!=6)&&(fdc.cmd!=12) ) fdc.wexec = 1;
					/* AMS II (Twinkle Soft): IOCS $4C (Read Deleted Data) on C0/H1/R4
					 * must not report CM. DIM/XDF images carry no DDAM info, so never
					 * flag CM for command 12. */
					if ( (ret&2)&&(fdc.cmd!=12) ) fdc.st2 |= 0x40;
					if ( ret&0x1c ) fdc.st0 |= 0x40;
					if ( ret&0x0c )	fdc.st1 |= 0x20;
					if ( ret&0x08 )	fdc.st2 |= 0x20;
					if ( ret&0x10 )	fdc.st2 |= 0x01;
				}
			}
		} else {
			fdc.st0 |= 0x48;
		}
		if ( fdc.st0&0x40 ) FDC_EPhaseEnd();
		else if ( fdct.speed && fdc.bufnum && ((fdc.cmd==6)||(fdc.cmd==12)) ) {
			fdct.kind  = FDCD_DATA;
			fdct.delay = FDC_SectorTicks((fdc.cyl<<1)+HD(prm0), prm0->r, prm0->n);
		}
		break;
	case 7:		/* Recalibrate */
		tk = fdc.cyl;
		fdc.st0 = prm1->us&7;
		fdc.cyl = 0;
		if ( (!FDD_IsReady(fdc.drv))&&(!fdc.ready) ) {
			fdc.st0 |= 0x48;		/* no FD */
		} else if ( (fdc.drv>=0)&&(fdc.drv<2) ) {
			fdc.st0 |= 0x20;		/* with FD and drive */
		} else {
			fdc.st0 |= 0x50;		/* no drive */
		}
		FDC_SeekDone(((fdc.st0&0x48)==0) ? FDC_SeekTicks(tk, 0) : 0);
		break;
	case 8:		/* SenseIntStatus */
		/* Only Seek/Recalibrate leave an interrupt status pending.   */
		/* Otherwise report 'invalid' (0x80) instead of the stale ST0  */
		/* of the previous command, which IOCS/9SCDRV would store as   */
		/* part of a ReadID result.                                    */
		if ( fdc.sipend ) {
			rsp->st0 = fdc.st0;
			rsp->st1 = fdc.cyl;
			fdc.st0 = 0x80;
			fdc.sipend = 0;
		} else {
			rsp->st0 = 0x80;
			rsp->st1 = fdc.cyl;
		}
		break;
	case 10:	/* ReadID */
		memset(&id, 0, sizeof(FDCID));
		fdc.st0 = prm1->us&7;
		if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) {
			if ( !FDD_Seek(fdc.drv, (fdc.cyl<<1)+HD(prm0), &id) ) {
				fdc.st0 |= 0x40;
				fdc.st1 |= 0x04;
			} else {
				ret = FDD_ReadID(fdc.drv, &id);
				if ( !ret ) {
					fdc.st0 |= 0x40;
					fdc.st1 |= 0x04;
				} else {
					if ( ret&2 ) fdc.st2 |= 0x40;
				}
			}
		} else {
			fdc.st0 |= 0x48;
		}
		rsp->c = id.c;
		rsp->h = id.h;
		rsp->r = id.r;
		rsp->n = id.n;
		rsp->st0 = fdc.st0;
		rsp->st1 = fdc.st1;
		rsp->st2 = fdc.st2;
		if ( fdct.speed && ((fdc.st0&0x48)==0) ) {
			fdct.kind  = FDCD_IDINT;
			fdct.delay = FDC_ScaleTicks((double)FDC_REV_TICKS / 16.0);
		} else {
			FDC_SetInt();
		}
		break;
	case 13:	/* WriteID */
		fdc.st0 = prm1->us&7;
		if ( FDD_IsReadOnly(fdc.drv) ) {
			fdc.st0 |= 0x40;
			fdc.st1 |= 0x02;
		} else if ( (FDD_IsReady(fdc.drv))||(fdc.ready) ) {
			fdc.bufnum = (prm2->sc)<<2;
			fdc.wexec = 1;
		} else {
			fdc.st0 |= 0x48;
		}
		if ( fdc.st0&0x40 ) FDC_EPhaseEnd();
		break;
	case 15:	/* Seek */
		tk = fdc.cyl;
		fdc.st0 = prm1->us&0x07;
		if ( FDD_IsReady(fdc.drv) ) {
			fdc.cyl = prm1->n;
			fdc.st0 |= 0x20;
		} else {
			fdc.st0 |= 0x48;
		}
		FDC_SeekDone(((fdc.st0&0x48)==0) ? FDC_SeekTicks(tk, fdc.cyl) : 0);
		break;
	}
}


static void FDC_NextTrack(void)
{
	FDCPRM0* prm0 = (FDCPRM0*)fdc.PrmBuf;
	if ( prm0->r==prm0->eot ) {
		if ( (MT(prm0))&&(!HD(prm0))&&(!prm0->h) ) {
			prm0->us |= 4;
			prm0->h = 1;
			prm0->r = 1;
		} else {
			FDC_EPhaseEnd();
			return;
		}
	} else {
		prm0->r++;
	}
	FDC_ExecCmd();
}


static void FDC_WriteBuffer(void)
{
	FDCPRM0* prm0 = (FDCPRM0*)fdc.PrmBuf;
	FDCPRM2* prm2 = (FDCPRM2*)fdc.PrmBuf;
	FDCID id;
	int i;

	switch ( fdc.cmd ) {
	case 5:		/* WriteData */
	case 9:		/* WriteDeletedData */
		id.c = prm0->c;
		id.h = prm0->h;
		id.r = prm0->r;
		id.n = prm0->n;
		if ( !FDD_Write(fdc.drv, &id, fdc.DataBuf, (fdc.cmd==9)?1:0) ) {
			fdc.st0 |= 0x40;
			fdc.st1 |= 0x04;
			FDC_SetInt();
		} else {
			FDC_NextTrack();
		}
		break;
	case 13:	/* WriteID */
		fdc.DataBuf[fdc.wrptr] = prm2->d;
		if ( !FDD_WriteID(fdc.drv, (fdc.cyl<<1)+HD(prm2), fdc.DataBuf, prm2->sc) ) {
			fdc.st0 |= 0x40;
			fdc.st1 |= 0x04;
		}
		FDC_EPhaseEnd();
		break;
	case 17:	/* ScanEqual */
		for (i=0; i<fdc.bufnum; i++) {
			if ( (fdc.DataBuf[i]!=0xff)&&(fdc.ScanBuf[i]!=fdc.DataBuf[i]) ) {
				fdc.st0 |= 0x40;
				fdc.st2 &= 0xf7;
				fdc.st2 |= 0x04;
				FDC_EPhaseEnd();
				break;
			}
		}
		FDC_NextTrack();
		break;
	case 25:	/* ScanLowOrEqual */
		for (i=0; i<fdc.bufnum; i++) {
			if ( fdc.DataBuf[i]!=0xff ) {
				if ( fdc.ScanBuf[i]>fdc.DataBuf[i] ) {
					fdc.st0 |= 0x40;
					fdc.st2 &= 0xf7;
					fdc.st2 |= 0x04;
					FDC_EPhaseEnd();
					break;
				} else if ( fdc.ScanBuf[i]<fdc.DataBuf[i] ) {
					break;
				}
			}
		}
		FDC_NextTrack();
		break;
	case 29:	/* ScanHighOrEqual */
		for (i=0; i<fdc.bufnum; i++) {
			if ( fdc.DataBuf[i]!=0xff ) {
				if ( fdc.ScanBuf[i]<fdc.DataBuf[i] ) {
					fdc.st0 |= 0x40;
					fdc.st2 &= 0xf7;
					fdc.st2 |= 0x04;
					FDC_EPhaseEnd();
					break;
				} else if ( fdc.ScanBuf[i]>fdc.DataBuf[i] ) {
					break;
				}
			}
		}
		FDC_NextTrack();
		break;
	}
}


/*
 *   I/O Read
 */
uint8_t FASTCALL FDC_Read(uint32_t adr)
{
	uint8_t ret = 0x00;
	if ( adr==0xe94001 ) {					/* FDC Status */
		ret  = 0x80;
		ret |= ((fdc.rdnum)&&(!fdc.wexec))?0x40:0;
		ret |= ((fdc.wrnum)||(fdc.rdnum))?0x10:0;
		ret &= ((fdc.rdnum==1)&&(fdc.cmd==8))?0xaf:0xff;
		if ( FDC_DataBusy() ) ret = 0x10;	/* executing: busy, no RQM */
		else if ( (fdct.delay > 0) && (fdct.kind == FDCD_SEEKINT) )
			ret |= (1 << fdct.seekdrv);	/* DnB: drive n is seeking */
	} else if ( adr==0xe94003 ) {           /* Read data */
		if ( FDC_DataBusy() ) {
			/* sector has not passed under the head yet */
		} else if ( fdc.bufnum ) {
			ret = fdc.DataBuf[fdc.rdptr++];
			if ( fdc.rdptr>=fdc.bufnum ) {
				fdc.rdptr = 0;
				FDC_NextTrack();
			}
		} else if ( fdc.rdnum ) {
			ret = fdc.RspBuf[fdc.rdptr++];
			fdc.rdnum--;
		}
	} else if ( adr==0xe94005 ) {
		if ( (fdc.ctrl&1)&&(FDD_IsReady(0)) ) ret = 0x80;
		if ( (fdc.ctrl&2)&&(FDD_IsReady(1)) ) ret = 0x80;
	}
	return ret;
}


/*
 *   I/O Write
 */
void FASTCALL FDC_Write(uint32_t adr, uint8_t data)
{
	if ( adr==0xe94003 ) {
		if ( fdc.bufnum ) {                 /* WriteData */
			fdc.DataBuf[fdc.wrptr++] = data;
			if ( fdc.wrptr>=fdc.bufnum ) {
				FDC_WriteBuffer();
				fdc.wrptr = 0;
			}
		} else {
			if ( fdc.wrnum ) {          /* Writing params */
				fdc.PrmBuf[fdc.wrptr++] = data;
				fdc.wrnum--;
			} else {                    /* Command start */
				fdc.cmd = data&0x1f;
				fdc.rdptr = 0;
				fdc.wrptr = 0;
				fdc.rdnum = 0;
				fdc.wrnum = CMD_TABLE[fdc.cmd];
				fdc.PrmBuf[fdc.wrptr++] = data;
			}
			if ( !fdc.wrnum ) {
				fdc.wrptr = 0;
				fdc.rdnum = DAT_TABLE[fdc.cmd];
				fdc.st1 = 0;
				fdc.st2 = 0;
				if ( (fdc.cmd==17)||(fdc.cmd==25)||(fdc.cmd==29) ) fdc.st2 |= 8;
				FDC_ExecCmd();
			}
		}
	} else if ( adr==0xe94005 ) {
		if ( (fdc.ctrl&0x01)&&(!(data&0x01)) ) {	/* Drive0 control (Down edge) */
			if ( fdc.ctrl&0x20 ) FDD_EjectFD(0);
			FDD_SetEMask(0, (fdc.ctrl&0x40)?1:0);
			FDD_SetBlink(0, (fdc.ctrl&0x80)?1:0);
		}
		if ( (fdc.ctrl&0x02)&&(!(data&0x02)) ) {	/* Drive1 control (Down edge) */
			if ( fdc.ctrl&0x20 ) FDD_EjectFD(1);
			FDD_SetEMask(1, (fdc.ctrl&0x40)?1:0);
			FDD_SetBlink(1, (fdc.ctrl&0x80)?1:0);
		}
		fdc.ctrl = data;
	} else if ( adr==0xe94007 ) {
		fdc.drv = (data&0x80)?(data&3):(-1);
		FDD_SetAccess(fdc.drv);
	}
}
