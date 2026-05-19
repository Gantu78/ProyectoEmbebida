/*
 * Juego 3: Comunicador de Código Morse
 *
 * Graba, decodifica y reproduce mensajes en código Morse.
 *
 *   PA10 → Inicio / Fin de grabación (mismo botón)
 *   PA11 → Tecla Morse: presión corta = punto, larga = raya
 *   PA12 → Reproducir mensaje grabado
 *   PA15 → Reiniciar (borra mensaje, vuelve a IDLE)
 *
 * Timings definidos por el diseñador:
 *   Presión  < 300 ms → punto  (.)  LEDs: 2 (0x03)
 *   Presión >= 300 ms → raya   (-)  LEDs: 6 (0x3F)
 *   Silencio >= 600 ms → fin de letra (decodificar)
 *
 * Capacidad máxima: 8 letras.
 *   Justificación: cada letra requiere 2 bytes (bits: uint8_t + longitud: uint8_t).
 *   8 letras × 2 bytes = 16 bytes de almacenamiento de señales Morse,
 *   más 8 bytes para la cadena de caracteres decodificados = 24 bytes totales.
 *   Dado que el APM32F103 dispone de 20 KB de SRAM, el límite es arbitrario
 *   y se elige 8 para mantener el sistema manejable con el display de 1 carácter.
 *
 * Reproducción: usa esperas activas con display_tick() en su interior, garantizando
 * que el display no se detenga en ningún momento (requisito del enunciado).
 *
 * Estados FSM:
 *   MORSE_IDLE      → esperando input
 *   MORSE_RECORDING → grabando señales con PA11
 *   MORSE_PLAYBACK  → reproduciendo (gestionado de forma bloqueante-display-aware)
 */

#include "apm32f10x.h"
#include "apm32_config.h"

/* ================================================================
 * Patrones de segmento – letras A-Z (mejor aproximación en 7 seg)
 * ================================================================ */
static const uint8_t LETTER_SEG[26] = {
    0x77, /* A: a,b,c,e,f,g     */
    0x7C, /* b: c,d,e,f,g       */
    0x39, /* C: a,d,e,f         */
    0x5E, /* d: b,c,d,e,g       */
    0x79, /* E: a,d,e,f,g       */
    0x71, /* F: a,e,f,g         */
    0x3D, /* G: a,c,d,e,f       */
    0x76, /* H: b,c,e,f,g       */
    0x06, /* I: b,c             */
    0x1E, /* J: b,c,d,e         */
    0x76, /* K: ≈ H             */
    0x38, /* L: d,e,f           */
    0x37, /* M: a,b,c,e,f (aprx)*/
    0x54, /* n: c,e,g           */
    0x3F, /* O: a,b,c,d,e,f     */
    0x73, /* P: a,b,e,f,g       */
    0x67, /* q: a,b,c,f,g       */
    0x50, /* r: e,g             */
    0x6D, /* S: a,c,d,f,g       */
    0x78, /* t: d,e,f,g         */
    0x3E, /* U: b,c,d,e,f       */
    0x1C, /* v: c,d,e           */
    0x3E, /* W: ≈ U             */
    0x76, /* X: ≈ H             */
    0x6E, /* Y: b,c,d,f,g       */
    0x5B, /* Z: a,b,d,e,g       */
};

/*
 * Tabla Morse A-Z
 * bits: bit N = señal N (0=punto, 1=raya), orden de transmisión
 * Ej. A (.-): bit0=0(punto), bit1=1(raya) → bits=0b10=2, len=2
 */
static const uint8_t MORSE_LEN[26]  = {
    2, 4, 4, 3, 1, 4, 3, 4, 2, 4, 3, 4, 2, 2, 3, 4, 4, 3, 3, 1, 3, 4, 3, 4, 4, 4
};
static const uint8_t MORSE_BITS[26] = {
 /* A  B   C   D  E  F   G   H  I   J   K   L  M  N  O  P    Q   R  S  T  U   V  W   X   Y   Z */
    2, 1,  5,  1, 0, 4,  3,  0, 0, 14,  5,  2, 3, 1, 7, 6,  11,  2, 0, 1, 4,  8, 6,  9, 13,  3
};

#define SEG_DASH  0x40u   /* '-' (solo segmento g = middle) */
#define SEG_OFF   0x00u
#define MAX_LETTERS 8u    /* capacidad máxima del mensaje   */

/* ================================================================
 * FSM
 * ================================================================ */
typedef enum {
    MORSE_IDLE,
    MORSE_RECORDING,
    MORSE_PLAYBACK,
    MORSE__N
} State;

typedef enum {
    EV_NONE,
    EV_BTN1,      /* PA10: inicio/fin grabación            */
    EV_DOT,       /* PA11 soltado rápido (< 300 ms)        */
    EV_DASH,      /* PA11 soltado largo  (>= 300 ms)       */
    EV_BTN3,      /* PA12: reproducir                      */
    EV_BTN4,      /* PA15: reset global                    */
    EV_TIMEOUT,   /* silencio >= 600 ms → decodificar letra */
    EV__N
} Event;

typedef void (*Action)(void);
typedef struct { State next; Action act; } Cell;
typedef struct { State current; const Cell (*table)[EV__N]; } FSM;

/* ================================================================
 * Variables globales
 * ================================================================ */
extern volatile uint32_t msTicks;

static uint8_t  display_seg[2]  = { SEG_DASH, SEG_DASH };
static uint8_t  display_digit   = 0;
static uint32_t last_disp_ms    = 0;

static char     message[MAX_LETTERS]; /* letras decodificadas           */
static uint8_t  message_len = 0;

static uint8_t  cur_bits = 0;         /* secuencia Morse actual (bits)  */
static uint8_t  cur_len  = 0;         /* cantidad de señales ingresadas */

static uint32_t last_signal_ms  = 0;  /* timestamp última señal         */
static uint8_t  morse_was_down  = 0;  /* estado anterior de PA11        */
static uint32_t morse_press_ms  = 0;  /* timestamp al presionar PA11    */

static uint8_t  led_flash_val   = 0;  /* patrón LED del flash actual    */
static uint32_t led_flash_ms    = 0;  /* timestamp inicio del flash      */

/* ================================================================
 * Utilidades de hardware compartidas con el bloque de reproducción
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

static void set_leds(uint8_t packed) {
    GPIOB->ODATA = (GPIOB->ODATA & ~(0xFu << 12)) | ((packed & 0x0Fu) << 12);
    GPIOA->ODATA = (GPIOA->ODATA & ~(0x3u <<  8)) | (((packed >> 4) & 0x03u) << 8);
}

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

/*
 * Espera bloqueante que sigue llamando display_tick().
 * Devuelve 1 si PA15 fue presionado (señal de stop).
 */
static uint8_t wait_ms_display(uint32_t ms) {
    uint32_t start = msTicks;
    while ((msTicks - start) < ms) {
        display_tick();
        if (!(GPIOA->IDATA & (1u << 15))) return 1; /* PA15 presionado */
    }
    return 0;
}

/* ================================================================
 * Decodificador Morse
 * ================================================================ */
static char decode_morse(uint8_t bits, uint8_t len) {
    uint8_t i;
    for (i = 0; i < 26; i++) {
        if (MORSE_LEN[i] == len && MORSE_BITS[i] == bits) return (char)('A' + i);
    }
    return '?';
}

/* ================================================================
 * Acciones FSM
 * ================================================================ */

/* Llamado internamente para decodificar la secuencia pendiente */
static void decode_pending(void) {
    if (cur_len == 0) return;
    char ch = decode_morse(cur_bits, cur_len);
    if (ch != '?' && message_len < MAX_LETTERS) {
        message[message_len++] = ch;
        /* Mostrar letra: dígito izquierdo = letra, derecho = posición */
        display_seg[1] = LETTER_SEG[(uint8_t)(ch - 'A')];
        display_seg[0] = (uint8_t)(message_len & 0x0Fu) | 0x00u;
        /* Reutilizar HEX_SEG para el número de posición (0-8) */
        static const uint8_t POS_DIG[9] = {
            0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F
        };
        display_seg[0] = POS_DIG[message_len];
    }
    cur_bits = 0;
    cur_len  = 0;
}

static void act_start_recording(void) {
    cur_bits = 0;
    cur_len  = 0;
    display_seg[1] = SEG_DASH;
    display_seg[0] = SEG_DASH;
}

static void act_end_recording(void) {
    decode_pending();     /* decodificar letra incompleta si la hay */
}

static void act_add_dot(void) {
    if (cur_len >= 4) return;
    /* bit ya es 0 (punto) en esa posición */
    cur_len++;
    last_signal_ms = msTicks;
    led_flash_val  = 0x03u;  /* 2 LEDs */
    led_flash_ms   = msTicks;
}

static void act_add_dash(void) {
    if (cur_len >= 4) return;
    cur_bits |= (1u << cur_len);   /* bit = 1 → raya */
    cur_len++;
    last_signal_ms = msTicks;
    led_flash_val  = 0x3Fu;  /* 6 LEDs */
    led_flash_ms   = msTicks;
}

static void act_decode_letter(void) {
    decode_pending();
}

static void act_reset(void) {
    message_len  = 0;
    cur_bits     = 0;
    cur_len      = 0;
    led_flash_val = 0;
    display_seg[0] = SEG_DASH;
    display_seg[1] = SEG_DASH;
}

/* ================================================================
 * Tabla de transición
 * ================================================================ */
static const Cell morse_table[MORSE__N][EV__N] = {

    [MORSE_IDLE] = {
        [EV_NONE]    = { MORSE_IDLE,      NULL               },
        [EV_BTN1]    = { MORSE_RECORDING, act_start_recording },
        [EV_DOT]     = { MORSE_IDLE,      NULL               },
        [EV_DASH]    = { MORSE_IDLE,      NULL               },
        [EV_BTN3]    = { MORSE_PLAYBACK,  NULL               }, /* guard en main */
        [EV_BTN4]    = { MORSE_IDLE,      act_reset          },
        [EV_TIMEOUT] = { MORSE_IDLE,      NULL               },
    },

    [MORSE_RECORDING] = {
        [EV_NONE]    = { MORSE_RECORDING, NULL               },
        [EV_BTN1]    = { MORSE_IDLE,      act_end_recording  }, /* fin de grabación */
        [EV_DOT]     = { MORSE_RECORDING, act_add_dot        },
        [EV_DASH]    = { MORSE_RECORDING, act_add_dash       },
        [EV_BTN3]    = { MORSE_RECORDING, NULL               }, /* ignorar */
        [EV_BTN4]    = { MORSE_IDLE,      act_reset          },
        [EV_TIMEOUT] = { MORSE_RECORDING, act_decode_letter  },
    },

    /*
     * PLAYBACK se gestiona bloqueante en el main loop.
     * Todas las entradas aquí regresan a IDLE por si algo llega
     * después de que run_playback() retorna.
     */
    [MORSE_PLAYBACK] = {
        [EV_NONE]    = { MORSE_IDLE, NULL       },
        [EV_BTN1]    = { MORSE_IDLE, NULL       },
        [EV_DOT]     = { MORSE_IDLE, NULL       },
        [EV_DASH]    = { MORSE_IDLE, NULL       },
        [EV_BTN3]    = { MORSE_IDLE, NULL       },
        [EV_BTN4]    = { MORSE_IDLE, act_reset  },
        [EV_TIMEOUT] = { MORSE_IDLE, NULL       },
    },
};

/* ================================================================
 * Motor FSM
 * ================================================================ */
static void fsm_dispatch(FSM *fsm, Event ev) {
    if (ev >= EV__N || fsm->current >= MORSE__N) return;
    const Cell *c = &fsm->table[fsm->current][ev];
    fsm->current = c->next;
    if (c->act) c->act();
}

/* ================================================================
 * Reproducción de mensaje (bloqueante-display-aware)
 *
 * Llama display_tick() en cada ciclo de espera para mantener
 * el display activo. Verifica PA15 para detención inmediata.
 *
 * Timings de reproducción:
 *   Punto: 200 ms activo | Raya: 600 ms activo
 *   Gap entre señales: 150 ms | Gap entre letras: 400 ms
 * ================================================================ */
static void run_playback(void) {
    uint8_t i, j;

    for (i = 0; i < message_len; i++) {
        if (message[i] == 0) break;

        uint8_t idx  = (uint8_t)(message[i] - 'A');
        uint8_t bits = MORSE_BITS[idx];
        uint8_t len  = MORSE_LEN[idx];

        /* Mostrar letra actual en dígito izquierdo, posición en derecho */
        static const uint8_t POS_DIG[9] = {
            0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F
        };
        display_seg[1] = LETTER_SEG[idx];
        display_seg[0] = POS_DIG[i + 1];

        for (j = 0; j < len; j++) {
            uint8_t is_dash  = (bits >> j) & 1u;
            uint32_t sig_dur = is_dash ? 600u : 200u;

            /* Señal activa: flash de LEDs */
            set_leds(is_dash ? 0x3Fu : 0x03u);
            if (wait_ms_display(sig_dur)) { set_leds(0); return; }

            /* Gap entre señales */
            set_leds(0);
            if (j < len - 1) {
                if (wait_ms_display(150u)) return;
            }
        }

        /* Gap entre letras */
        if (i < message_len - 1) {
            if (wait_ms_display(400u)) return;
        }
    }
}

/* ================================================================
 * Detección de tecla Morse (PA11) sin debounce estándar:
 * se mide la duración real de la presión para clasificar dot/dash.
 * Retorna: 0=nada, 1=punto detectado, 2=raya detectada
 * ================================================================ */
static uint8_t morse_key_poll(void) {
    uint8_t is_down = !(GPIOA->IDATA & (1u << 11));

    if (is_down && !morse_was_down) {
        morse_was_down = 1;
        morse_press_ms = msTicks;
        return 0;
    }
    if (!is_down && morse_was_down) {
        morse_was_down = 0;
        uint32_t dur = msTicks - morse_press_ms;
        if (dur < 5)   return 0;           /* glitch */
        return (dur < 300u) ? 1u : 2u;    /* 1=punto, 2=raya */
    }
    return 0;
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

    FSM morse = { .current = MORSE_IDLE, .table = morse_table };

    while (1) {

        /* ── Display: refrescar continuamente ── */
        display_tick();

        /* ── PA15: reset global (funciona en cualquier estado) ── */
        if (debounce(15)) {
            fsm_dispatch(&morse, EV_BTN4);
            continue;
        }

        /* ── Lógica por estado ── */
        switch (morse.current) {

            /* -------------------------------------------------------- */
            case MORSE_IDLE:
                display_seg[0] = SEG_DASH;
                display_seg[1] = SEG_DASH;
                set_leds(0);

                if (debounce(10)) fsm_dispatch(&morse, EV_BTN1);
                if (debounce(12) && message_len > 0)
                    fsm_dispatch(&morse, EV_BTN3);
                break;

            /* -------------------------------------------------------- */
            case MORSE_RECORDING: {
                /* LED flash no-bloqueante: 300 ms de duración */
                if (msTicks - led_flash_ms < 300u) set_leds(led_flash_val);
                else                               set_leds(0);

                /* Fin de letra: silencio >= 600 ms con secuencia pendiente */
                if (cur_len > 0 && !morse_was_down
                        && (msTicks - last_signal_ms) >= 600u) {
                    fsm_dispatch(&morse, EV_TIMEOUT);
                }

                /* Tecla Morse: clasificar punto/raya por duración */
                uint8_t mk = morse_key_poll();
                if (mk == 1) fsm_dispatch(&morse, EV_DOT);
                if (mk == 2) fsm_dispatch(&morse, EV_DASH);

                /* PA10: terminar grabación */
                if (debounce(10)) fsm_dispatch(&morse, EV_BTN1);
                break;
            }

            /* -------------------------------------------------------- */
            case MORSE_PLAYBACK:
                /*
                 * Reproducción bloqueante con display activo.
                 * wait_ms_display() llama display_tick() en cada ciclo
                 * y sale antes si PA15 es presionado.
                 */
                run_playback();
                morse.current = MORSE_IDLE;   /* volver a IDLE al terminar */
                break;
        }
    }
    return 0;
}