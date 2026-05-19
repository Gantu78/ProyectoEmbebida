/*
 * Juego 2: Calculadora Interactiva
 *
 * Ingresa dos números de 6 bits via LEDs (binario). El display muestra
 * su valor en hexadecimal en tiempo real. Soporta suma y resta.
 *
 * La misma función de cada botón cambia según el estado de la FSM:
 *
 *  Estado         │ PA10          │ PA11          │ PA12       │ PA15
 *  ───────────────┼───────────────┼───────────────┼────────────┼──────────────
 *  INPUT_A / _B   │ cursor ←      │ cursor →      │ toggle bit │ confirmar
 *  SELECT_OP      │ alternar S/r  │ alternar S/r  │ (nada)     │ confirmar
 *  RESULT         │ (nada)        │ (nada)        │ (nada)     │ reiniciar
 *
 * Decisión de diseño – resultados negativos:
 *   La resta puede dar un resultado negativo (rango: -63 a +63).
 *   Se muestra en complemento a 2 de 8 bits en hexadecimal.
 *   Ejemplo: 0 - 63 = -63 → 0xC1 → se muestra "C1".
 *   Esto es consistente con la representación estándar en sistemas embebidos.
 */

#include "apm32f10x.h"
#include "apm32_config.h"

/* ================================================================
 * Patrones de segmento hexadecimal (0-9, A-F)
 * bit0=a 1=b 2=c 3=d 4=e 5=f 6=g
 * ================================================================ */
static const uint8_t HEX_SEG[16] = {
    0x3F, /* 0: a,b,c,d,e,f   */
    0x06, /* 1: b,c            */
    0x5B, /* 2: a,b,d,e,g      */
    0x4F, /* 3: a,b,c,d,g      */
    0x66, /* 4: b,c,f,g        */
    0x6D, /* 5: a,c,d,f,g      */
    0x7D, /* 6: a,c,d,e,f,g    */
    0x07, /* 7: a,b,c          */
    0x7F, /* 8: todos          */
    0x6F, /* 9: a,b,c,d,f,g    */
    0x77, /* A: a,b,c,e,f,g    */
    0x7C, /* b: c,d,e,f,g      */
    0x39, /* C: a,d,e,f        */
    0x5E, /* d: b,c,d,e,g      */
    0x79, /* E: a,d,e,f,g      */
    0x71, /* F: a,e,f,g        */
};

#define SEG_S    0x6Du  /* 'S' = suma  (= dígito 5)     */
#define SEG_r    0x50u  /* 'r' = resta (e,g)             */
#define SEG_OFF  0x00u

/* ================================================================
 * FSM
 * ================================================================ */
typedef enum {
    CALC_INPUT_A,   /* ingreso del primer número  */
    CALC_SELECT_OP, /* selección de operación     */
    CALC_INPUT_B,   /* ingreso del segundo número */
    CALC_RESULT,    /* visualización del resultado */
    CALC__N
} State;

/*
 * Los eventos son los 4 botones físicos.
 * La FSM decide qué significa cada botón en cada estado.
 */
typedef enum { EV_NONE, EV_BTN1, EV_BTN2, EV_BTN3, EV_BTN4, EV__N } Event;

typedef void (*Action)(void);
typedef struct { State next; Action act; } Cell;
typedef struct { State current; const Cell (*table)[EV__N]; } FSM;

/* ================================================================
 * Variables globales
 * ================================================================ */
extern volatile uint32_t msTicks;

static uint8_t  display_seg[2] = { 0, 0 };
static uint8_t  display_digit  = 0;
static uint32_t last_disp_ms   = 0;

static uint8_t  num_a       = 0;   /* primer operando (6 bits)  */
static uint8_t  num_b       = 0;   /* segundo operando          */
static uint8_t  operation   = 0;   /* 0 = suma, 1 = resta       */
static uint8_t  cursor      = 0;   /* posición del cursor (0-5) */
static uint8_t  current_num = 0;   /* número en edición         */
static int16_t  result_val  = 0;   /* resultado para LEDs       */

/* ================================================================
 * Acciones FSM
 * ================================================================ */

/* INPUT_A / INPUT_B */
static void act_cursor_left(void)  { if (cursor > 0) cursor--; }
static void act_cursor_right(void) { if (cursor < 5) cursor++; }
static void act_toggle_bit(void)   { current_num ^= (1u << cursor); }

/* INPUT_A → SELECT_OP */
static void act_save_a(void) {
    num_a       = current_num & 0x3Fu;
    current_num = 0;
    cursor      = 0;
}

/* SELECT_OP */
static void act_toggle_op(void) { operation ^= 1; }

/* SELECT_OP → INPUT_B */
static void act_start_b(void) {
    current_num = 0;
    cursor      = 0;
}

/* INPUT_B → RESULT */
static void act_compute(void) {
    num_b = current_num & 0x3Fu;

    int16_t res;
    if (operation == 0) res = (int16_t)num_a + (int16_t)num_b;
    else                res = (int16_t)num_a - (int16_t)num_b;

    result_val = res;

    /*
     * Representación en display:
     *  Positivo (0 a 126): hex directo, ej. 126 → "7E"
     *  Negativo (-1 a -63): complemento a 2 de 8 bits, ej. -63 → "C1"
     *  Documentado en el informe.
     */
    uint8_t dr = (uint8_t)(res & 0xFF);
    display_seg[0] = HEX_SEG[dr & 0x0Fu];
    display_seg[1] = HEX_SEG[(dr >> 4) & 0x0Fu];
}

/* RESULT → INPUT_A */
static void act_reset(void) {
    num_a = num_b = operation = cursor = current_num = 0;
    result_val = 0;
}

/* ================================================================
 * Tabla de transición
 *
 * La misma tecla tiene distinto efecto según el estado.
 * Celdas con act=NULL son transiciones válidas sin efecto lateral.
 * ================================================================ */
static const Cell calc_table[CALC__N][EV__N] = {

    [CALC_INPUT_A] = {
        [EV_NONE] = { CALC_INPUT_A,   NULL           },
        [EV_BTN1] = { CALC_INPUT_A,   act_cursor_left  }, /* cursor ← */
        [EV_BTN2] = { CALC_INPUT_A,   act_cursor_right }, /* cursor → */
        [EV_BTN3] = { CALC_INPUT_A,   act_toggle_bit   }, /* toggle   */
        [EV_BTN4] = { CALC_SELECT_OP, act_save_a       }, /* confirmar A */
    },

    [CALC_SELECT_OP] = {
        [EV_NONE] = { CALC_SELECT_OP, NULL           },
        [EV_BTN1] = { CALC_SELECT_OP, act_toggle_op  }, /* S ↔ r */
        [EV_BTN2] = { CALC_SELECT_OP, act_toggle_op  }, /* S ↔ r */
        [EV_BTN3] = { CALC_SELECT_OP, NULL           }, /* sin efecto */
        [EV_BTN4] = { CALC_INPUT_B,   act_start_b    }, /* confirmar op */
    },

    [CALC_INPUT_B] = {
        [EV_NONE] = { CALC_INPUT_B,  NULL           },
        [EV_BTN1] = { CALC_INPUT_B,  act_cursor_left  },
        [EV_BTN2] = { CALC_INPUT_B,  act_cursor_right },
        [EV_BTN3] = { CALC_INPUT_B,  act_toggle_bit   },
        [EV_BTN4] = { CALC_RESULT,   act_compute      }, /* calcular */
    },

    [CALC_RESULT] = {
        [EV_NONE] = { CALC_RESULT,   NULL           },
        [EV_BTN1] = { CALC_RESULT,   NULL           }, /* sin efecto */
        [EV_BTN2] = { CALC_RESULT,   NULL           },
        [EV_BTN3] = { CALC_RESULT,   NULL           },
        [EV_BTN4] = { CALC_INPUT_A,  act_reset      }, /* reiniciar */
    },
};

/* ================================================================
 * Motor FSM
 * ================================================================ */
static void fsm_dispatch(FSM *fsm, Event ev) {
    if (ev >= EV__N || fsm->current >= CALC__N) return;
    const Cell *c = &fsm->table[fsm->current][ev];
    fsm->current = c->next;
    if (c->act) c->act();
}

/* ================================================================
 * Hardware: display no-bloqueante
 * ================================================================ */
static void display_tick(void) {
    if (msTicks - last_disp_ms < 5) return;
    last_disp_ms = msTicks;
    GPIOB->ODATA |= (1u << 8) | (1u << 9);
    GPIOA->ODATA  = (GPIOA->ODATA & ~0xFFu) | (~display_seg[display_digit] & 0xFFu);
    if (display_digit == 0) GPIOB->ODATA &= ~(1u << 8);
    else                    GPIOB->ODATA &= ~(1u << 9);
    display_digit ^= 1;
}

/* ================================================================
 * Hardware: LEDs (packed = 6 bits, bit0→PB12 … bit5→PA9)
 * ================================================================ */
static void set_leds(uint8_t packed) {
    GPIOB->ODATA = (GPIOB->ODATA & ~(0xFu << 12)) | ((packed & 0x0Fu) << 12);
    GPIOA->ODATA = (GPIOA->ODATA & ~(0x3u <<  8)) | (((packed >> 4) & 0x03u) << 8);
}

/* ================================================================
 * Hardware: debounce no-bloqueante
 * ================================================================ */
static uint8_t debounce(uint16_t pin) {
    static uint16_t estado     = 0xFFFF;
    static uint32_t ultimo[16] = { 0 };
    uint8_t pres = !(GPIOA->IDATA & (1u << pin));
    uint8_t solt = (estado & (1u << pin)) != 0;
    if (pres) {
        if (solt && (msTicks - ultimo[pin]) > 20) {
            estado     &= ~(1u << pin);
            ultimo[pin] = msTicks;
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
 * Lógica de display según estado
 * ================================================================ */
static void update_display(FSM *calc) {
    switch (calc->current) {

        case CALC_INPUT_A:
        case CALC_INPUT_B:
            /* Hex del número en edición (0x00-0x3F) */
            display_seg[0] = HEX_SEG[current_num & 0x0Fu];
            display_seg[1] = HEX_SEG[(current_num >> 4) & 0x0Fu];
            break;

        case CALC_SELECT_OP:
            /* Mostrar 'S' (suma) o 'r' (resta) en dígito derecho */
            display_seg[0] = operation ? SEG_r : SEG_S;
            display_seg[1] = SEG_OFF;
            break;

        case CALC_RESULT:
            /* display_seg ya fue calculado en act_compute(); no sobreescribir */
            break;

        default: break;
    }
}

/* ================================================================
 * LEDs según estado:
 *  - INPUT:  cursor parpadea sobre el valor actual (indicador de posición)
 *  - RESULT: muestra en binario los 6 bits bajos del resultado
 * ================================================================ */
static void update_leds(FSM *calc) {
    switch (calc->current) {

        case CALC_INPUT_A:
        case CALC_INPUT_B: {
            uint8_t leds = current_num;
            /* Parpadeo: invertir el bit de cursor cada ~150 ms */
            if ((msTicks / 150u) % 2u == 0u) leds ^= (1u << cursor);
            set_leds(leds);
            break;
        }

        case CALC_RESULT: {
            uint8_t leds = (result_val < 0) ? 0u : (uint8_t)(result_val & 0x3Fu);
            set_leds(leds);
            break;
        }

        default:
            set_leds(0);
            break;
    }
}

/* ================================================================
 * main
 * ================================================================ */
int main(void) {
    APM32_Init();
    SysTick_Init();

    RCM->APB2CLKEN |= (1u << 2) | (1u << 3) | (1u << 0);
    AFIO->REMAP1_B.SWJCFG = 0x2;

    GPIOA->CFGLOW = 0x33333333u;
    GPIOA->CFGHIG = 0x88888833u;
    GPIOB->CFGHIG = 0x33334433u;

    GPIOA->ODATA |= (1u << 10) | (1u << 11) | (1u << 12) | (1u << 15);
    GPIOB->ODATA |= (1u <<  8) | (1u <<  9);

    FSM calc = { .current = CALC_INPUT_A, .table = calc_table };

    while (1) {
        /* ── Display: refrescar continuamente ── */
        display_tick();
        update_display(&calc);
        update_leds(&calc);

        /* ── Botones → eventos FSM ── */
        if (debounce(10)) fsm_dispatch(&calc, EV_BTN1);
        if (debounce(11)) fsm_dispatch(&calc, EV_BTN2);
        if (debounce(12)) fsm_dispatch(&calc, EV_BTN3);
        if (debounce(15)) fsm_dispatch(&calc, EV_BTN4);
    }
    return 0;
}