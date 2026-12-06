/*
 * main_stm32.c —— STM32F407VGT6 电子琴算法原型（Proteus + Keil 仿真用）
 *
 * 定位：层级 1 电路与时序仿真。验证合成算法、矩阵键盘扫描、
 *       ADSR 波形（Proteus 示波器观察 DAC 输出）、事件日志（虚拟终端）。
 * 说明：采用寄存器直操作 + HSI 内部时钟，不依赖外部晶振与 HAL 库，
 *       以保证在 Proteus 外设模型下稳定运行；采样率取 24 kHz（仿真降速，
 *       波形验证为主；实物树莓派版为 48 kHz，仅常数不同）。
 *
 * 资源分配（与 Proteus 电路一一对应）：
 *   PB0~PB3   键盘行 R1~R4（输出，推挽，扫描拉低）
 *   PB4~PB7   键盘列 C1~C4（输入，内部上拉）
 *   PA4       DAC1_OUT1 —— 音频输出（接示波器 / 功放+扬声器）
 *   PA2/PA3   USART2 TX/RX —— 115200 调试日志（接虚拟终端）
 *   TIM2      24 kHz 更新中断 —— 音频采样节拍
 *   SysTick   1 ms 系统节拍 —— 键盘扫描时基
 */
#include <stdint.h>
#include "synth.h"

/* ============ 寄存器定义（CMSIS 风格，避免依赖 HAL） ============ */
#define PERIPH_BASE   0x40000000UL
#define RCC_BASE      (PERIPH_BASE + 0x23800UL)
#define FLASH_BASE    (PERIPH_BASE + 0x23C00UL)
#define GPIOA_BASE    (PERIPH_BASE + 0x20000UL)
#define GPIOB_BASE    (PERIPH_BASE + 0x20400UL)
#define TIM2_BASE     (PERIPH_BASE + 0x00000UL)
#define USART2_BASE   (PERIPH_BASE + 0x04400UL)
#define DAC_BASE      (PERIPH_BASE + 0x07400UL)
#define SYSCFG_BASE   (PERIPH_BASE + 0x10000UL)

typedef struct { volatile uint32_t ACR, KEYR, OPTKEYR, SR, CR, AR,
                 RESERVED, OBR, WRPR; } FLASH_t;

typedef struct { volatile uint32_t CR, PLLCFGR, CFGR, AHB1ENR, AHB2ENR,
                 AHB3ENR, RESERVED0, APB1ENR, APB2ENR, RESERVED1[3], AHB1LPENR,
                 AHB2LPENR, AHB3LPENR, RESERVED2, APB1LPENR, APB2LPENR,
                 RESERVED3[2], BDCR, CSR, RESERVED4[2], SSCGR, PLLI2SCFGR; } RCC_t;
typedef struct { volatile uint32_t MODER, OTYPER, OSPEEDR, PUPDR, IDR, ODR,
                 BSRR, LCKR, AFRL, AFRH; } GPIO_t;
typedef struct { volatile uint32_t CR1, CR2, SMCR, DIER, SR, EGR, CCMR1,
                 CCMR2, CCER, CNT, PSC, ARR, RESERVED0, CCR1, CCR2, CCR3,
                 CCR4, RESERVED1, DCR, DMAR, OR; } TIM_t;
typedef struct { volatile uint32_t SR, DR, BRR, CR1, CR2, CR3, GTPR; } USART_t;
typedef struct { volatile uint32_t CR, SWTRIGR, DHR12R1, DHR12L1, DHR8R1,
                 DHR12R2, DHR12L2, DHR8R2, DHR12RD, DHR12LD, DHR8RD,
                 DOR1, DOR2, SR; } DAC_t;

#define FLASH ((FLASH_t*)FLASH_BASE)
#define RCC   ((RCC_t*)RCC_BASE)
#define GPIOA ((GPIO_t*)GPIOA_BASE)
#define GPIOB ((GPIO_t*)GPIOB_BASE)
#define TIM2  ((TIM_t*)TIM2_BASE)
#define USART ((USART_t*)USART2_BASE)
#define DAC   ((DAC_t*)DAC_BASE)

#define SAMPLE_RATE_HZ 24000U
#define SCAN_PERIOD_MS   2U
#define DEBOUNCE_COUNT   5U          /* 5 x 2ms = 10ms 消抖 */

/* ============ 键盘映射与状态 ============ */
/* 4x4 键盘 -> MIDI 音符：C4(60) 起连续 16 个半音 */
static const uint8_t key_note[4][4] = {
    { 60, 61, 62, 63 },   /* C4 C#4 D4 D#4   （行 R1） */
    { 64, 65, 66, 67 },   /* E4 F4 F#4 G4    （行 R2） */
    { 68, 69, 70, 71 },   /* G#4 A4 A#4 B4   （行 R3） */
    { 72, 73, 74, 75 },   /* C5 C#5 D5 D#5   （行 R4） */
};
static volatile uint8_t key_stable[4][4];   /* 消抖后的稳定状态 */
static uint8_t key_raw_last[4][4];          /* 上次原始读数 */
static uint8_t key_cnt[4][4];               /* 连续一致计数 */
static volatile uint8_t g_tick_1ms = 0;

/* ============ 底层初始化（寄存器直操） ============ */

static void clock_init(void)
{
    /* HSI 16MHz -> PLL(M=16,N=336,P=4) -> SYSCLK 84MHz, APB1=42MHz */
    RCC->CR |= (1U << 0);                       /* HSI ON */
    while (!(RCC->CR & (1U << 1))) {}           /* 等待 HSI 稳定 */
    RCC->CFGR |= (1U << 21) | (1U << 19);       /* APB1 = HCLK/2 (PPRE1=100) */
    RCC->PLLCFGR = (16U << 0)                   /* PLLM=16: 16MHz/16=1MHz */
                 | (336U << 6)                  /* PLLN=336: VCO=336MHz */
                 | (0U << 16)                   /* PLLP=4 (bit16=0 -> /4): 84MHz */
                 | (1U << 22);                  /* PLLSRC = HSI */
    RCC->CR |= (1U << 24);                      /* PLL ON */
    while (!(RCC->CR & (1U << 25))) {}          /* 等待 PLL 锁定 */
    FLASH->ACR = 2 | (1U << 8);                 /* 84MHz 需 2 等待周期 + 预取 */
    RCC->CFGR |= (1U << 1) | (1U << 0);         /* SW = PLL */
    while (!((RCC->CFGR >> 2) & 3U)) {}         /* 等待切换完成 */
}

static void gpio_init(void)
{
    RCC->AHB1ENR |= (1U << 0) | (1U << 1);      /* GPIOA/B 时钟 */
    /* PA4 模拟模式（DAC），PA2/PA3 复用 AF7（USART2） */
    GPIOA->MODER |= (3U << 8)                   /* PA4 analog */
                  | (2U << 4)  | (2U << 6);     /* PA2/PA3 AF */
    GPIOA->AFRL |= (7U << 8) | (7U << 12);      /* AFRL2/3 = AF7 */
    /* PB0~PB3 输出推挽（行）；PB4~PB7 输入上拉（列） */
    GPIOB->MODER |= (1U << 0) | (1U << 2) | (1U << 4) | (1U << 6);
    GPIOB->PUPDR |= (1U << 8) | (1U << 10) | (1U << 12) | (1U << 14);
    GPIOB->ODR |= 0xF;                          /* 行线初始全为高 */
}

static void tim2_init(void)
{
    RCC->APB1ENR |= (1U << 0);                  /* TIM2 时钟 */
    TIM2->PSC = 0;                              /* 84MHz */
    TIM2->ARR = (84000000U / SAMPLE_RATE_HZ) - 1U;   /* 24kHz 更新 */
    TIM2->DIER |= (1U << 0);                    /* 更新中断 */
    TIM2->CR1 |= (1U << 0);                     /* 计数开始 */
    *(volatile uint32_t*)(0xE000E100UL + 4*28) = (1U << 0);  /* NVIC TIM2 使能(IRQ28) */
}

static void dac_init(void)
{
    RCC->APB1ENR |= (1U << 29);                 /* DAC 时钟 */
    DAC->CR |= (1U << 0);                       /* EN1：无触发(TEN=0)，DHR 3 周期后自动转 DOR */
}

static void usart2_init(void)
{
    RCC->APB1ENR |= (1U << 17);                 /* USART2 时钟 */
    USART->BRR = 365;                           /* 42MHz/115200 = 364.6 -> 365 */
    USART->CR1 |= (1U << 3) | (1U << 2) | (1U << 0);  /* TE|RE|UE */
}

static void systick_init(void)
{
    *(volatile uint32_t*)0xE000E010UL = 0;      /* CTRL */
    *(volatile uint32_t*)0xE000E014UL = 84000 - 1; /* LOAD: 1ms @84MHz */
    *(volatile uint32_t*)0xE000E018UL = 0;      /* VAL */
    *(volatile uint32_t*)0xE000E010UL = 7;      /* ENABLE|TICKINT|CLKSOURCE */
    *(volatile uint32_t*)(0xE000E100UL + 4*15) = (1U << 0);  /* NVIC SysTick(IRQ15) */
}

/* ============ UART 日志（轮询发送） ============ */
static void uart_putc(char c)
{
    while (!(USART->SR & (1U << 7))) {}         /* 等待 TXE */
    USART->DR = (uint8_t)c;
}
static void uart_puts(const char *s) { while (*s) uart_putc(*s++); }
static void uart_putu(uint32_t v)
{
    char b[11]; int i = 10; b[10] = 0;
    do { b[--i] = '0' + (v % 10U); v /= 10U; } while (v);
    uart_puts(&b[i]);
}

/* ============ 键盘扫描（2ms 周期 + 10ms 消抖） ============ */
static void keypad_scan(void)
{
    uint8_t r, c;
    for (r = 0; r < 4; r++) {
        GPIOB->ODR = (uint16_t)~(1U << r);      /* 行 r 拉低，其余高 */
        for (c = 0; c < 4; c++) {
            uint8_t pressed = ((GPIOB->IDR >> (4 + c)) & 1U) ? 0 : 1;
            if (pressed == key_raw_last[r][c]) {
                if (++key_cnt[r][c] >= DEBOUNCE_COUNT && pressed != key_stable[r][c]) {
                    key_stable[r][c] = pressed;
                    if (pressed) {
                        synth_note_on(key_note[r][c], 100, 0);
                        uart_puts("ON  "); uart_putu(key_note[r][c]); uart_puts("\r\n");
                    } else {
                        synth_note_off(key_note[r][c]);
                        uart_puts("OFF "); uart_putu(key_note[r][c]); uart_puts("\r\n");
                    }
                }
            } else {
                key_raw_last[r][c] = pressed;
                key_cnt[r][c] = 0;
            }
        }
        GPIOB->ODR = 0xF;                       /* 恢复行线全高 */
    }
}

/* ============ 中断服务 ============ */
void SysTick_Handler(void)
{
    if (g_tick_1ms < SCAN_PERIOD_MS) { g_tick_1ms++; return; }
    g_tick_1ms = 0;
    keypad_scan();
}

void TIM2_IRQHandler(void)
{
    TIM2->SR &= ~1U;                            /* 清更新标志 */
    {
        int16_t s = synth_render_sample();      /* 渲染 1 样本（24kHz） */
        DAC->DHR12R1 = (uint32_t)((s >> 4) + 2048) & 0xFFF;  /* int16 -> 12 位单极性 */
    }
}

/* ============ 主函数 ============ */
int main(void)
{
    uint32_t r, c;
    clock_init();
    gpio_init();
    usart2_init();
    synth_init(SAMPLE_RATE_HZ);
    dac_init();
    tim2_init();
    systick_init();

    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++) {
            key_stable[r][c] = 0; key_raw_last[r][c] = 0; key_cnt[r][c] = 0;
        }

    uart_puts("\r\n=== Proteus ePiano prototype ready ===\r\n");

    while (1) {
        /* 原型主循环空闲（渲染在 TIM2 中断完成）；
           可在此扩展：自动演奏测试序列、状态打印等 */
    }
}
