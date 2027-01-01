/*
 * STM32F407 / F427 Position-Independent High-Speed Flashloader (KittyFlash 0x8A)
 *
 * SRAM Layout (0x20000000):
 *   0x20000000 .. 0x2000007F : Control Block (kf_ctrl_t, 128 bytes, up to 24 sectors / 2 MB)
 *   0x20000080 .. 0x200007FF : Position-independent Thumb-2 code (this file, entry at 0x20000080)
 *   0x20000800 .. 0x20000FFF : Stack (2 KB, SP = 0x20001000)
 *   0x20001000 .. 0x20002FFF : Ping buffer (8 KB)
 *   0x20003000 .. 0x20004FFF : Pong buffer (8 KB)
 *
 * Commands (written to ctrl->cmd by ESP32-S3 over SWD, cleared to 0 when done):
 *   1 = CRC32 scan of up to 24 STM32F4 sectors (writes ctrl->sector_crc[0..23])
 *   2 = Erase sectors indicated by ctrl->erase_mask (bits 0..23; Bank 2 uses SNB=s+4)
 *   3 = Program Ping/Pong slot (addr=ctrl->prog_addr, len=ctrl->prog_len,
 *       src=ctrl->prog_src), 32-bit parallel PSIZE=x32 + hardware CRC32 accumulation
 *   4 = Reset hardware CRC32 unit (DR=0xFFFFFFFF)
 */
#include <stdint.h>

#define RCC_AHB1ENR    (*(volatile uint32_t *)0x40023830U)
#define CRC_DR         (*(volatile uint32_t *)0x40023000U)
#define CRC_CR         (*(volatile uint32_t *)0x40023008U)

#define FLASH_KEYR     (*(volatile uint32_t *)0x40023C04U)
#define FLASH_SR       (*(volatile uint32_t *)0x40023C0CU)
#define FLASH_CR       (*(volatile uint32_t *)0x40023C10U)

#define FLASH_KEY1     0x45670123U
#define FLASH_KEY2     0xCDEF89ABU

#define FLASH_SR_BSY   (1U << 16)
#define FLASH_SR_ERRS  (0xF2U)
#define FLASH_CR_PG    (1U << 0)
#define FLASH_CR_SER   (1U << 1)
#define FLASH_CR_STRT  (1U << 16)
#define FLASH_CR_PSIZE_32 (2U << 8)
#define FLASH_CR_LOCK  (1U << 31)

typedef struct
{
    volatile uint32_t cmd;          /* +0x00: 0=idle, 1=crc_scan, 2=erase, 3=prog, 4=crc_reset */
    volatile uint32_t status;       /* +0x04: 0=ok, non-zero=FLASH_SR error bits */
    volatile uint32_t erase_mask;     /* +0x08: bit i -> erase sector i (0..23) */
    volatile uint32_t prog_addr;      /* +0x0C: destination Flash address (4-byte aligned) */
    volatile uint32_t prog_src;       /* +0x10: source SRAM buffer address */
    volatile uint32_t prog_len;       /* +0x14: byte count (multiple of 4) */
    volatile uint32_t crc_out;        /* +0x18: accumulated hardware CRC32 */
    volatile uint32_t sector_count;   /* +0x1C: number of sectors to scan (<=24) */
    volatile uint32_t sector_crc[24]; /* +0x20..+0x7F: per-sector hardware CRC32 */
} kf_ctrl_t;

#define CTRL ((kf_ctrl_t *)0x20000000U)

static inline void flash_wait_busy(void)
{
    while ((FLASH_SR & FLASH_SR_BSY) != 0U)
    {
    }
}

static inline void flash_unlock(void)
{
    if ((FLASH_CR & FLASH_CR_LOCK) != 0U)
    {
        FLASH_KEYR = FLASH_KEY1;
        FLASH_KEYR = FLASH_KEY2;
    }
}

static inline uint32_t sector_size_bytes(uint32_t idx)
{
    /* Bank 1 (0..11) and Bank 2 (12..23) share identical 4x16K + 1x64K + 7x128K layout. */
    uint32_t m = (idx >= 12U) ? (idx - 12U) : idx;
    if (m < 4U)
        return 16U * 1024U;
    if (m == 4U)
        return 64U * 1024U;
    return 128U * 1024U;
}

__attribute__((section(".entry"), noreturn))
void kitty_flashloader_entry(void)
{
    /* Mask all interrupts immediately so no stale NVIC/SysTick ISR can hijack the loader. */
    __asm volatile("cpsid i" ::: "memory");
    /* Enable STM32F4 hardware CRC clock */
    RCC_AHB1ENR |= (1U << 12);
    flash_unlock();

    for (;;)
    {
        uint32_t cmd = CTRL->cmd;
        if (cmd == 0U)
        {
            continue;
        }

        uint32_t err = 0U;
        if (cmd == 1U)
        {
            /* Fast hardware CRC32 scan across STM32F4 sectors 0..sector_count-1 (up to 24 / 2 MB) */
            uint32_t count = CTRL->sector_count;
            if (count > 24U)
                count = 24U;
            uint32_t addr = 0x08000000U;
            for (uint32_t s = 0U; s < count; ++s)
            {
                uint32_t sz = sector_size_bytes(s);
                CRC_CR = 1U; /* Reset CRC DR to 0xFFFFFFFF */
                const volatile uint32_t *p = (const volatile uint32_t *)addr;
                uint32_t words = sz >> 2;
                for (uint32_t i = 0U; i < words; ++i)
                {
                    CRC_DR = p[i];
                }
                CTRL->sector_crc[s] = CRC_DR;
                addr += sz;
            }
        }
        else if (cmd == 2U)
        {
            /* Erase only sectors marked in erase_mask.
             * RM0090 / ST HAL FLASH_Erase_Sector: Bank 1 sectors 0..11 use SNB 0..11;
             * Bank 2 sectors 12..23 (STM32F427/F429 2 MB dual-bank) use SNB 16..27 (s + 4). */
            uint32_t mask = CTRL->erase_mask;
            FLASH_SR = FLASH_SR_ERRS;
            for (uint32_t s = 0U; s < 24U; ++s)
            {
                if ((mask & (1U << s)) == 0U)
                    continue;
                uint32_t snb = (s > 11U) ? (s + 4U) : s;
                flash_wait_busy();
                FLASH_CR = FLASH_CR_SER | FLASH_CR_PSIZE_32 | (snb << 3);
                FLASH_CR |= FLASH_CR_STRT;
                flash_wait_busy();
                err |= (FLASH_SR & FLASH_SR_ERRS);
                if (err != 0U)
                    break;
            }
            FLASH_CR = 0U;
        }
        else if (cmd == 3U)
        {
            /* 32-bit parallel program + hardware CRC32 verification.
             *
             * 1. Skip words whose source AND current Flash content are both 0xFFFFFFFF:
             *    erased words need no programming cycle (PSIZE=x32 is the 2.7-3.6 V
             *    hardware limit; skipping saves tPROG on sparse/LZ4-padded images).
             *    Reading dst[i] first keeps verification honest: a word is only skipped
             *    when Flash really already holds 0xFFFFFFFF, so stale non-erased data is
             *    still detected by the CRC below.
             * 2. Wait for BSY after every written word (hardware requirement), but move
             *    the read-back verification out of the program loop: after the burst is
             *    done, stream every word back from Flash into the hardware CRC unit in
             *    one tight loop, avoiding interleaved Flash read stalls per word.
             */
            uint32_t dst_addr = CTRL->prog_addr;
            uint32_t src_addr = CTRL->prog_src;
            uint32_t words = CTRL->prog_len >> 2;
            volatile uint32_t *dst = (volatile uint32_t *)dst_addr;
            const volatile uint32_t *src = (const volatile uint32_t *)src_addr;

            FLASH_SR = FLASH_SR_ERRS;
            FLASH_CR = FLASH_CR_PG | FLASH_CR_PSIZE_32;
            for (uint32_t i = 0U; i < words; ++i)
            {
                uint32_t w = src[i];
                if (w == 0xFFFFFFFFU && dst[i] == 0xFFFFFFFFU)
                {
                    continue;
                }
                dst[i] = w;
                __asm volatile("dsb" ::: "memory");
                flash_wait_busy();
            }
            err = (FLASH_SR & FLASH_SR_ERRS);
            FLASH_CR = 0U;
            __asm volatile("dsb" ::: "memory");
            for (uint32_t i = 0U; i < words; ++i)
            {
                CRC_DR = dst[i]; /* Read back from Flash directly into hardware CRC32 */
            }
            CTRL->crc_out = CRC_DR;
        }
        else if (cmd == 4U)
        {
            CRC_CR = 1U;
            CTRL->crc_out = CRC_DR;
        }

        CTRL->status = err;
        __asm volatile("dsb" ::: "memory");
        CTRL->cmd = 0U;
    }
}
