/*
 *  PIA.C - uPD8255 (only the bare minimum)
 */

#include "common.h"
#include "joystick.h"
#include "pia.h"
#include "adpcm.h"
#include "m68000.h"

typedef struct {
	uint8_t PortA;
	uint8_t PortB;
	uint8_t PortC;
	uint8_t Ctrl;
} PIA;

static PIA pia;

int PIA_StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] = 
	{
      SFVAR(pia.PortA),
      SFVAR(pia.PortB),
      SFVAR(pia.PortC),
      SFVAR(pia.Ctrl),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "X68K_PIA", false);

   /* JoyPortData is the software-visible PIA strobe latch. It is not stored
    * in the PIA savestate, so reconstruct it from the restored Port C bits. */
   if (ret && load)
   {
      Joystick_Write(0, (pia.PortC & 0x10) ? 0xff : 0x00);
      Joystick_Write(1, (pia.PortC & 0x20) ? 0xff : 0x00);
   }

	return ret;
}

void PIA_Init(void)
{
	pia.PortA = 0xff;
	pia.PortB = 0xff;
	pia.PortC = 0x0b;
	pia.Ctrl = 0;

   /* The PIA reset value leaves both joystick select lines low. Keep the
    * joystick-side strobe latches synchronized with Port C on every reset. */
   Joystick_Write(0, 0x00);
   Joystick_Write(1, 0x00);
}

void FASTCALL PIA_Write(uint32_t adr, uint8_t data)
{
	uint8_t mask, bit, portc = pia.PortC;
	if ( adr==0xe9a005 )
   {
      portc = pia.PortC;
      pia.PortC = data;
      if ( (portc&0x0f)!=(pia.PortC&0x0f) ) ADPCM_SetPan(pia.PortC&0x0f);
      if ( (portc&0x10)!=(pia.PortC&0x10) ) Joystick_Write(0, (uint8_t)((data&0x10)?0xff:0x00));
      if ( (portc&0x20)!=(pia.PortC&0x20) ) Joystick_Write(1, (uint8_t)((data&0x20)?0xff:0x00));
   }
   else if ( adr==0xe9a007 )
   {
      if ( !(data&0x80) )
      {
         portc = pia.PortC;
         bit = (data>>1)&7;
         mask = 1<<bit;
         if ( data&1 )
            pia.PortC |= mask;
         else
            pia.PortC &= ~mask;
         if ( (portc&0x0f)!=(pia.PortC&0x0f) ) ADPCM_SetPan(pia.PortC&0x0f);
         if ( (portc&0x10)!=(pia.PortC&0x10) ) Joystick_Write(0, (uint8_t)((data&1)?0xff:0x00));
         if ( (portc&0x20)!=(pia.PortC&0x20) ) Joystick_Write(1, (uint8_t)((data&1)?0xff:0x00));
      }
   }
	else if ( adr==0xe9a001 )
		Joystick_Write(0, data);
	else if (adr == 0xe9a003)
		Joystick_Write(1, data);
}

uint8_t FASTCALL PIA_Read(uint32_t adr)
{
	if ( adr==0xe9a001 )
	{
		uint8_t data = Joystick_Read(0);

		/* Port C bits 7 and 6 pull the port 1 trigger lines low (PC7 -> bit 6,
		 * PC6 -> bit 5), whatever the pad type. The Fellow multitap driver
		 * (mtdrv.x) probes with PC7 and waits for bit 6 to follow it. */
		if ( pia.PortC & 0x80 )
			data &= (uint8_t)~0x40;
		if ( pia.PortC & 0x40 )
			data &= (uint8_t)~0x20;
		return data;
	}
	if ( adr==0xe9a003 )
		return Joystick_Read(1);
	if ( adr==0xe9a005 )
		return pia.PortC;
	return 0xff;
}
