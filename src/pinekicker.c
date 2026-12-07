/*
  BSD 2-Clause License

  Copyright (c) 2026, Gergely Gati

  Redistribution and use in source and binary forms, with or without
  modification, are permitted provided that the following conditions are met:

  1. Redistributions of source code must retain the above copyright notice, this
     list of conditions and the following disclaimer.

  2. Redistributions in binary form must reproduce the above copyright notice,
     this list of conditions and the following disclaimer in the documentation
     and/or other materials provided with the distribution.

  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
  AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
  DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
  FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
  DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
  SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
  CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
  OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
  OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#ifndef UNIT_TEST
#include "nrf.h"
#include "core_cm4.h"
#endif

#include "sha256.h"

#include "uECC.h"
#include "pinekicker.h"
#include "pubkey.h"

#ifndef NULL
#define NULL ((void *)0L)
#endif

#ifndef MIN
#define MIN(a,b) (((a)<(b))?(a):(b))
#endif

extern uint32_t __ramfunc_load_start__;
extern uint32_t __ramfunc_load_end__;
extern uint32_t __ramfunc_start__;
extern uint32_t __ramfunc_end__;

#ifdef UNIT_TEST
uint32_t __ramfunc_load_start__;
uint32_t __ramfunc_load_end__;
uint32_t __ramfunc_start__;
uint32_t __ramfunc_end__;
#endif

typedef void (*entry_fn_t)(void);

static int nrf_present=0;
const char verstag[] __attribute__((used, section(".verstag")))="\0" PINEKICKER_VERSION_STRING;

#define NRF_I_MAX (9999)


#ifndef UNIT_TEST
__attribute__((section(".ramfunc"))) int write_mcu_flash(uintptr_t addr, const uint8_t *data, int32_t len)
{
  uintptr_t base_addr = 0;
  
  if( addr != (addr&~3ul) || len != (len&~3ul) ) return(-1);

  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Wen;
  for (int32_t i = 0; i < len; i += 4)
  {
    uint32_t word = *(uint32_t *)(data + i);
    *((volatile uint32_t *)(addr+base_addr) + i/4) = word;
    if(nrf_present) while (NRF_NVMC->READY == NVMC_READY_READY_Busy);
  }
  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren;
  if(nrf_present) while (NRF_NVMC->READY == NVMC_READY_READY_Busy);

  return(0);
}
#else
int write_mcu_flash(uintptr_t addr, const uint8_t *data, int32_t len)
{
  glob_flash_writes++;
  return(0);
}
#endif

static int set_slot_status(volatile const uintptr_t status, uint32_t desired)
{
    if((status&3)!=0) return(-1);
    uint32_t current = *((uint32_t *)status);
    if ((current & desired) != desired) return(-1);
    uint32_t mask = desired | ~current; // write only new '0's
    return(write_mcu_flash((uintptr_t)status, (const uint8_t *)&mask, sizeof(mask)));
}

static const struct slot_header *find_slot_header(uintptr_t base)
{
  for (uintptr_t off = 0; off < SLOT_SCAN_LIMIT; off += 4)
  {
    struct slot_header *h = (struct slot_header *)(base + off);
    if(h->magic == SLOT_MAGIC) return(h);
  }
  return(NULL);
}

static volatile const struct slot_header *pick_newest(volatile const struct slot_header *a, volatile const struct slot_header *b, uint32_t want_status)
{
  volatile const struct slot_header *best = NULL;

  if(a && a->status == want_status) best = a;
  if(b && b->status == want_status
      && (!best || b->version > best->version))
    best = b;

  return(best);
}

const volatile struct slot_header *choose_slot(volatile const struct slot_header *a, volatile const struct slot_header *b)
{
  volatile const struct slot_header *s;

  s = pick_newest(a, b, SLOT_STATUS_NEW);
  if(s!=NULL) return(s);
  s = pick_newest(a, b, SLOT_STATUS_TESTING1);
  if(s!=NULL) return(s);
  s = pick_newest(a, b, SLOT_STATUS_TESTING2);
  if(s!=NULL) return(s);
  s = pick_newest(a, b, SLOT_STATUS_TESTING3);
  if(s!=NULL) return(s);

  s = pick_newest(a, b, SLOT_STATUS_CONFIRMED);
  if(s!=NULL) return(s);

  // fallback path: STALE, FAILED, rest (oldest first)
  if(!a) return(b);
  if(!b) return(a);
  if(a->status != b->status)
  {
    if(a->status == SLOT_STATUS_STALE) return(a);
    if(b->status == SLOT_STATUS_STALE) return(b);
    if(a->status == SLOT_STATUS_FAILED) return(a);
    if(b->status == SLOT_STATUS_FAILED) return(b);
  }
  return(b->version < a->version ? b : a);
}

static bool verify_signature(uintptr_t slot_base, volatile const struct slot_header *h)
{
  uint8_t *data=(uint8_t *)slot_base;
  struct sha256 sha;
  static uint8_t buf[128];
  uint8_t sha256[SHA256_BYTES_SIZE];
  int i,valid;
  static const uint8_t ff=0xff;

  // sha
  if(h==NULL) return(false);
  if(h->length<sizeof(struct slot_header)) return(false);
  sha256_init(&sha);
  uint32_t offs_begin = ((uint8_t *)h) - data + offsetof(struct slot_header, status);
  uint32_t offs_end   = ((uint8_t *)h) - data + sizeof(struct slot_header);
  uint32_t max_len    = SLOT_BASE_B - SLOT_BASE_A;
  if( max_len<h->length || offs_begin>=h->length || offs_end>h->length ) return(false);
  for(i=0;i<offs_end;i+=1)
  {
    if(i<offs_begin) sha256_append(&sha, &data[i], 1);
    else sha256_append(&sha, &ff, 1);
  }
  for(i=offs_end; i<h->length; i+=sizeof(buf))
  {
    size_t len = MIN(sizeof(buf), h->length-i);
    sha256_append(&sha, &data[i], len);
  }
  sha256_finalize_bytes(&sha, sha256);
  
  // signature
  uECC_Curve curve = uECC_secp256r1();
  valid = uECC_verify(pubkey, sha256, sizeof(sha256), (const uint8_t *)h->signature, curve);
  
  return(valid ? true : false);
}

#ifndef UNIT_TEST
static void __attribute__((naked)) handover(volatile uint32_t *vtor)
{
  __set_FAULTMASK(0);
  __set_PRIMASK(0);
  __DSB();
  __ISB();

  asm volatile (".syntax unified        \n"
                "    msr  msp, %0       \n"
                "    bx   %1            \n"
                :
                : "r" (vtor[0]), "r" (vtor[1]));
}
#endif

static bool jump_to_app(uintptr_t slot_base, volatile const struct slot_header *h)
{
    if(h->length < 8 || h->vtor_offset > h->length - 8) return(false);
#ifndef UNIT_TEST

    if(((slot_base + h->vtor_offset) & 0xff) != 0) return(false);

    volatile uint32_t *vtor = (uint32_t *)(slot_base + h->vtor_offset);

    if((vtor[0] & 0x7) != 0) return(false);

    __disable_irq();

    SysTick->CTRL = 0;
    for(int i = 0; i < 8; i++)
    {
        NVIC->ICER[i] = 0xFFFFFFFF;
        NVIC->ICPR[i] = 0xFFFFFFFF;
    }

    SCB->VTOR = (uint32_t)vtor;

    handover(vtor);

    while(1);
#else
    glob_jump_base = slot_base;
    return(true);
#endif
}

void boot_main(void)
{
  uint32_t reset_reas = 0;
  int i=0;

#ifndef UNIT_TEST
  reset_reas = NRF_POWER->RESETREAS;
  NRF_POWER->RESETREAS = reset_reas;
  reset_reas &= ~(POWER_RESETREAS_RESETPIN_Msk | POWER_RESETREAS_SREQ_Msk | POWER_RESETREAS_OFF_Msk);
  
  for(i=0; NRF_NVMC->READY == NVMC_READY_READY_Busy && i<NRF_I_MAX; i++) asm("nop");
  if(i<NRF_I_MAX) nrf_present=1;

  if(nrf_present)
  {
    // FIXME: enable after application test
    //const uint16_t revision = (uint16_t)NRF_FICR->INFO.VARIANT;
    //if(revision >= 0x4730u) *(volatile uint32_t *)0x40000550u = 0u;  /* G0+: APPROTECT.FORCEPROTECT */
  }
#endif

  // copy ramfunc to ram
  uint32_t *to   = &__ramfunc_start__;
  uint32_t *from = &__ramfunc_load_start__;
  while(from < &__ramfunc_load_end__) *to++ = *from++;

  // search firmare slots
  volatile const struct slot_header *ha = find_slot_header(SLOT_BASE_A);
  volatile const struct slot_header *hb = find_slot_header(SLOT_BASE_B);
#ifdef UNIT_TEST
  if(ha!=NULL) glob_found++;
  if(hb!=NULL) glob_found++;
#endif

  while(1)
  {
    volatile const struct slot_header *s = choose_slot(ha, hb);
#ifndef UNIT_TEST
    if(s==NULL) while(1); // nothing bootable
#else
    if(s==NULL) return;
#endif

    uintptr_t base = (s == ha) ? SLOT_BASE_A : SLOT_BASE_B;
    // Attempt each slot at most once, even if updating its status fails.
    if(s == ha) ha = NULL;
    else hb = NULL;

#ifdef UNIT_TEST
    if(glob_verify_signatures)
#endif
    if(!verify_signature(base, s))
    {
      set_slot_status((uintptr_t)&s->status, SLOT_STATUS_FAILED);
      continue;
    }

    if(s->status == SLOT_STATUS_NEW)           set_slot_status((uintptr_t)&s->status, SLOT_STATUS_TESTING1);
    else if(s->status == SLOT_STATUS_TESTING1) set_slot_status((uintptr_t)&s->status, SLOT_STATUS_TESTING2);
    else if(s->status == SLOT_STATUS_TESTING2) set_slot_status((uintptr_t)&s->status, SLOT_STATUS_TESTING3);
    else if(s->status == SLOT_STATUS_TESTING3) set_slot_status((uintptr_t)&s->status, SLOT_STATUS_STALE);

    if(jump_to_app(base, s)) break;
  }
}
