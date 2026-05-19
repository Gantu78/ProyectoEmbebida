/*
 * Juego 1: Rotación de Cuadro
 *
 * Un "cuadro" (arco de segmentos) rota en 4 posiciones por los dos
 * displays de 7 segmentos. Los LEDs indican el nivel de velocidad.
 *
 *   PA10 → Aumentar velocidad   (más LEDs encendidos)
 *   PA11 → Disminuir velocidad  (menos LEDs)
 *   PA12 → Cambiar dirección    (horario ↔ antihorario)
 *   PA15 → Pausa / Reanudar
 *
 * Posiciones de rotación (sentido horario):
 *   POS_0: cuadro superior en dígito DERECHO
 *   POS_1: cuadro superior en dígito IZQUIERDO
 *   POS_2: cuadro inferior en dígito IZQUIERDO
 *   POS_3: cuadro inferior en dígito DERECHO
 *
 * Cada game file reemplaza src/main.c manteniendo el resto del proyecto.
 */

#include "apm32f10x.h"
#include "apm32_config.h"

/* ================================================================
 * Patrones de segmento
 * bit0=a(top) 1=b(top-R) 2=c(bot-R) 3=d(bot) 4=e(bot-L) 5=f(top-L) 6=g(mid)
 * ================================================================ */
#define SEG_UPPER  0x63u   /* a,b,f,g  → cuadro superior: 0b01100011 */
#define SEG_LOWER  0x5Cu   /* c,d,e,g  → cuadro inferior: 0b01011100 */
#define SEG_OFF    0x00u

/* ================================================================
 * FSM
 * ================================================================ */
typedef enum { POS_0, POS_1, POS_2, POS_3, POS__N } State;

typedef enum {
    EV_NONE,
    EV_TICK_CW,     /* timer: avanzar horario      */
    EV_TICK_CCW,    /* timer: avanzar antihorario  */
    EV_SPEED_UP,    /* PA10: más velocidad          */
    EV_SPEED_DOWN,  /* PA11: menos velocidad        */
    EV_PAUSE,       /* PA15: pausa / reanuda        */
    EV__N
} Event;

typedef void (*Action)(void);
typedef struct { State next; Action act; } Cell;
typedef struct { State current; const Cell (*table)[EV__N]; } FSM;

/* ================================================================
 * Estado global del juego
 * ================================================================ */
extern volatile uint32_t msTicks;

static uint8_t  display_seg[2]  = { SEG_UPPER, SEG_OFF };
static uint8_t  display_digit   = 0;
static uint32_t last_disp_ms    = 0;

static uint8_t  speed_level = 3;      /* 1 (lento) ... 6 (rápido) */
static uint8_t  paused      = 0;
static uint8_t  dir_cw      = 1;      /* 1 = horario, 0 = antihorario */
static uint32_t last_rot_ms = 0;

/* ms por paso de rotación según nivel (índice 0 sin uso) */
static const uint32_t SPEED_MS[7] = { 0, 800, 500, 300, 200, 100, 50 };

/* Segmentos por posición → [dig_der (unidades), dig_izq (decenas)] */
static const uint8_t POS_SEGS[4][2] = {
    { SEG_UPPER, SEG_OFF   },   /* POS_0 */
    { SEG_OFF,   SEG_UPPER },   /* POS_1 */
    { SEG_OFF,   SEG_LOWER },   /* POS_2 */
    { SEG_LOWER, SEG_OFF   },   /* POS_3 */
};

/* ================================================================
 * Acciones FSM
 * ================================================================ */
static void act_rot(void)        { /* display se actualiza en el loop */ }
static void act_speed_up(void)   { if (speed_level < 6) speed_level++; }
static void act_speed_down(void) { if (speed_level > 1) speed_level--; }
static void act_pause(void)      { paused ^= 1; }

/* ================================================================
 * Tabla de transición
 * Las transiciones CW y CCW permiten que el mismo cuadro rote en
 * ambas direcciones sin duplicar los 4 estados.
 * ================================================================ */
static const Cell rot_table[POS__N][EV__N] = {
    [POS_0] = {
        [EV_NONE]       = { POS_0, NULL           },
        [EV_TICK_CW]    = { POS_1, act_rot        },
        [EV_TICK_CCW]   = { POS_3, act_rot        },
        [EV_SPEED_UP]   = { POS_0, act_speed_up   },
        [EV_SPEED_DOWN] = { POS_0, act_speed_down },
        [EV_PAUSE]      = { POS_0, act_pause      },
    },
    [POS_1] = {
        [EV_NONE]       = { POS_1, NULL           },
        [EV_TICK_CW]    = { POS_2, act_rot        },
        [EV_TICK_CCW]   = { POS_0, act_rot        },
        [EV_SPEED_UP]   = { POS_1, act_speed_up   },
        [EV_SPEED_DOWN] = { POS_1, act_speed_down },
        [EV_PAUSE]      = { POS_1, act_pause      },
    },
    [POS_2] = {
        [EV_NONE]       = { POS_2, NULL           },
        [EV_TICK_CW]    = { POS_3, act_rot        },
        [EV_TICK_CCW]   = { POS_1, act_rot        },
        [EV_SPEED_UP]   = { POS_2, act_speed_up   },
        [EV_SPEED_DOWN] = { POS_2, act_speed_down },
        [EV_PAUSE]      = { POS_2, act_pause      },
    },
    [POS_3] = {
        [EV_NONE]       = { POS_3, NULL           },
        [EV_TICK_CW]    = { POS_0, act_rot        },
        [EV_TICK_CCW]   = { POS_2, act_rot        },
        [EV_SPEED_UP]   = { POS_3, act_speed_up   },
        [EV_SPEED_DOWN] = { POS_3, act_speed_down },
        [EV_PAUSE]      = { POS_3, act_pause      },
    },
};

/* ================================================================
 * Motor FSM
 * ================================================================ */
static void fsm_dispatch(FSM *fsm, Event ev) {
    if (ev >= EV__N || fsm->current >= POS__N) return;
    const Cell *c = &fsm->table[fsm->current][ev];
    fsm->current = c->next;
    if (c->act) c->act();
}

/* ================================================================
 * Hardware: display no-bloqueante (refresca cada 5 ms)
 * Cada dígito recibe 5 ms de tiempo activo → 100 Hz total.
 * ================================================================ */
static void display_tick(void) {
    if (msTicks - last_disp_ms < 5) return;
    last_disp_ms = msTicks;

    /* Anti-ghosting: apagar transistores antes de cambiar segmentos */
    GPIOB->ODATA |= (1u << 8) | (1u << 9);
    /* Escribir patrón invertido (ánodo común: 0 = segmento ON) */
    GPIOA->ODATA  = (GPIOA->ODATA & ~0xFFu) | (~display_seg[display_digit] & 0xFFu);
    /* Activar el transistor del dígito activo */
    if (display_digit == 0) GPIOB->ODATA &= ~(1u << 8);  /* dígito derecho  */
    else                    GPIOB->ODATA &= ~(1u << 9);  /* dígito izquierdo */
    display_digit ^= 1;
}

/* ================================================================
 * Hardware: LEDs (packed = 6 bits, bit0 → PB12, bit5 → PA9)
 * ================================================================ */
static void set_leds(uint8_t packed) {
    GPIOB->ODATA = (GPIOB->ODATA & ~(0xFu << 12)) | ((packed & 0x0Fu) << 12);
    GPIOA->ODATA = (GPIOA->ODATA & ~(0x3u <<  8)) | (((packed >> 4) & 0x03u) << 8);
}

/* ================================================================
 * Hardware: debounce no-bloqueante (detección de flanco con 20 ms)
 * ================================================================ */
static uint8_t debounce(uint16_t pin) {
    static uint16_t estado     = 0xFFFF;
    static uint32_t ultimo[16] = { 0 };
    uint8_t pres = !(GPIOA->IDATA & (1u << pin));
    uint8_t solt = (estado & (1u << pin)) != 0;
    if (pres) {
        if (solt && (msTicks - ultimo[pin]) > 20) {
            estado      &= ~(1u << pin);
            ultimo[pin]  = msTicks;
            return 1;
        }
    } else {
        if (!solt && (msTicks - ultimo[pin]) > 20) {
            estado     |= (1u << pin);
            ultimo[pin] = msTicks;
        }
    }
    return 0;
}

/* ================================================================
 * main
 * ================================================================ */
int main(void) {
    APM32_Init();
    SysTick_Init();

    /* Relojes: GPIOA (bit2), GPIOB (bit3), AFIO (bit0) */
    RCM->APB2CLKEN |= (1u << 2) | (1u << 3) | (1u << 0);
    /* Liberar PA15 desactivando JTAG pero manteniendo SWD */
    AFIO->REMAP1_B.SWJCFG = 0x2;

    GPIOA->CFGLOW = 0x33333333u;  /* PA0-7:  salidas push-pull (segmentos) */
    GPIOA->CFGHIG = 0x88888833u;  /* PA8-9:  salidas (LEDs), PA10-15: entradas */
    GPIOB->CFGHIG = 0x33334433u;  /* PB8-9:  transistores, PB12-15: LEDs */

    /* Activar pull-up en botones y apagar transistores */
    GPIOA->ODATA |= (1u << 10) | (1u << 11) | (1u << 12) | (1u << 15);
    GPIOB->ODATA |= (1u <<  8) | (1u <<  9);

    FSM rot = { .current = POS_0, .table = rot_table };

    while (1) {
        /* ── Display: refrescar continuamente ── */
        display_tick();

        /* ── Display: sincronizar con posición FSM ── */
        display_seg[0] = POS_SEGS[rot.current][0];
        display_seg[1] = POS_SEGS[rot.current][1];

        /* ── LEDs: N LEDs = nivel N (máscara de N bits bajos) ── */
        set_leds((1u << speed_level) - 1u);

        /* ── Botones → eventos FSM ── */
        if (debounce(10)) fsm_dispatch(&rot, EV_SPEED_UP);
        if (debounce(11)) fsm_dispatch(&rot, EV_SPEED_DOWN);
        if (debounce(12)) dir_cw ^= 1;                          /* dirección directa */
        if (debounce(15)) fsm_dispatch(&rot, EV_PAUSE);

        /* ── Timer de rotación: avanzar si no está pausado ── */
        if (!paused && (msTicks - last_rot_ms) >= SPEED_MS[speed_level]) {
            last_rot_ms = msTicks;
            fsm_dispatch(&rot, dir_cw ? EV_TICK_CW : EV_TICK_CCW);
        }
    }
    return 0;
}