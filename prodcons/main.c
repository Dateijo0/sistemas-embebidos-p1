/*
 * Productores / consumidor multihilo con FreeRTOS en la FRDM-KL46Z
 *
 *  - 3 hilos productores (activos 0..3 según el botón derecho, SW1 = PTC3)
 *  - Consumidor repartido en 4 hilos:
 *      A: coge el dato de la cola de mensajes
 *      B: parpadea el LED verde al empezar a procesar cada dato
 *      C: actualiza el LCD  [nº productores][mensajes pendientes]
 *      D: escribe el dato por UART0 (OpenSDA, 115200 8N1)
 *
 * IPC usado :
 *  - Colas de mensajes:     productores -> A, A -> D
 *  - Task notifications:    A -> B, A -> C, productores -> C, botón -> C
 *  - Semáforo binario:      ISR del botón -> tarea del botón
 *  - Mutex:                 protege el nº de productores activos (variable compartida)
 */
#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#include "MKL46Z4.h"
#include "board.h"
#include "pin_mux.h"
#include "clock_config.h"
#include "fsl_debug_console.h"

#include "lcd.h"

/* Reloj interno de referencia necesario para el LCD */
static void irclk_ini(void)
{
    MCG->C1 |= MCG_C1_IRCLKEN_MASK | MCG_C1_IREFSTEN_MASK;
    MCG->C2 &= ~MCG_C2_IRCS_MASK;   /* 0 = IRC lento (32 kHz) */
}

/* ---------------- Parámetros ---------------- */
#define MAX_PRODUCERS    3
#define QUEUE_LEN        20
#define UART_QUEUE_LEN   8
#define PROD_PERIOD_MS   1000   /* tiempo "obteniendo" cada dato (+100 ms * id) */
#define CONS_PROC_MS     600    /* tiempo "procesando" cada dato */
#define LED_BLINK_MS     100
#define DEBOUNCE_MS      30

/* LED verde = PTD5 (activo a nivel bajo), botón derecho SW1 = PTC3 */
#define LED_GREEN_PIN    5
#define BTN_RIGHT_PIN    3

/* ---------------- Tipos y variables globales ---------------- */
typedef struct {
    uint8_t  producer;   /* id del productor (1..3) */
    uint32_t seq;        /* nº de dato de ese productor */
    uint32_t value;      /* dato arbitrario */
} msg_t;

static QueueHandle_t     q_data;       /* productores -> hilo A */
static QueueHandle_t     q_uart;       /* hilo A -> hilo D */
static SemaphoreHandle_t sem_button;   /* ISR botón -> tarea botón (binario) */
static SemaphoreHandle_t mtx_nprod;    /* protege g_n_producers */

static TaskHandle_t h_led;             /* hilo B */
static TaskHandle_t h_lcd;             /* hilo C */

static uint8_t g_n_producers = 0;      /* siempre accedido con mtx_nprod */

/* ---------------- Nº de productores activos (con mutex) ---------------- */
static uint8_t nprod_get(void)
{
    uint8_t n;
    xSemaphoreTake(mtx_nprod, portMAX_DELAY);
    n = g_n_producers;
    xSemaphoreGive(mtx_nprod);
    return n;
}

static void nprod_next(void)             /* 0 -> 1 -> 2 -> 3 -> 0 ... */
{
    xSemaphoreTake(mtx_nprod, portMAX_DELAY);
    g_n_producers = (g_n_producers + 1) % (MAX_PRODUCERS + 1);
    xSemaphoreGive(mtx_nprod);
}

/* ---------------- Hardware ---------------- */
static void led_green_init(void)
{
    SIM->SCGC5 |= SIM_SCGC5_PORTD_MASK;
    PORTD->PCR[LED_GREEN_PIN] = PORT_PCR_MUX(1);
    GPIOD->PDDR |= (1u << LED_GREEN_PIN);
    GPIOD->PSOR  = (1u << LED_GREEN_PIN);          /* apagado */
}
static inline void led_green_on(void)  { GPIOD->PCOR = (1u << LED_GREEN_PIN); }
static inline void led_green_off(void) { GPIOD->PSOR = (1u << LED_GREEN_PIN); }

/* Botón con pull-up e interrupción en flanco de bajada (pulsación) */
static void button_right_init(void)
{
    SIM->SCGC5 |= SIM_SCGC5_PORTC_MASK;
    PORTC->PCR[BTN_RIGHT_PIN] = PORT_PCR_MUX(1) | PORT_PCR_PE_MASK | PORT_PCR_PS_MASK
                              | PORT_PCR_IRQC(0xA);          /* 0xA = IRQ en flanco de bajada */
    GPIOC->PDDR &= ~(1u << BTN_RIGHT_PIN);

    PORTC->ISFR = (1u << BTN_RIGHT_PIN);                     /* borra posibles avisos previos */
    NVIC_ClearPendingIRQ(PORTC_PORTD_IRQn);
    NVIC_EnableIRQ(PORTC_PORTD_IRQn);
}

/* ISR del botón: solo avisa a la tarea mediante el semáforo binario */
void PORTC_PORTD_IRQHandler(void)
{
    BaseType_t woken = pdFALSE;

    if (PORTC->ISFR & (1u << BTN_RIGHT_PIN)) {
        PORTC->ISFR = (1u << BTN_RIGHT_PIN);                 /* borrar flag (write-1-to-clear) */
        xSemaphoreGiveFromISR(sem_button, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

/* ---------------- Productores ---------------- */
static void producer_task(void *arg)
{
    uint8_t  id  = (uint8_t)(uintptr_t)arg;
    uint32_t seq = 0;
    msg_t    m;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PROD_PERIOD_MS + 100u * id));   /* "obtener" el dato */

        if (id > nprod_get())                /* productor desactivado: no produce */
            continue;

        m.producer = id;
        m.seq      = ++seq;
        m.value    = id * 1000u + seq;       /* dato arbitrario */

        if (xQueueSend(q_data, &m, pdMS_TO_TICKS(100)) == pdPASS)
            xTaskNotifyGive(h_lcd);          /* hay un pendiente más */
        /* si la cola está llena, se descarta el dato */
    }
}

/* ---------------- Consumidor ---------------- */
/* A: recoge el dato de la cola y reparte el trabajo */
static void consumer_get_task(void *arg)
{
    msg_t m;
    (void)arg;

    for (;;) {
        xQueueReceive(q_data, &m, portMAX_DELAY);

        xTaskNotifyGive(h_lcd);              /* un pendiente menos */
        xTaskNotifyGive(h_led);              /* empieza el procesado: chispa del LED */
        xQueueSend(q_uart, &m, 0);           /* dato para la UART */

        vTaskDelay(pdMS_TO_TICKS(CONS_PROC_MS));   /* simula el procesamiento */
    }
}

/* B: LED */
static void consumer_led_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        led_green_on();
        vTaskDelay(pdMS_TO_TICKS(LED_BLINK_MS));
        led_green_off();
    }
}

/* C: LCD  ->  [nº productores (2 díg.)][pendientes (2 díg.)] */
static void consumer_lcd_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* se despierta ante cualquier cambio */

        uint32_t pending = uxQueueMessagesWaiting(q_data);
        lcd_display_dec((uint16_t)(nprod_get() * 100u + pending));
    }
}

/* D: UART */
static void consumer_uart_task(void *arg)
{
    msg_t m;
    (void)arg;

    for (;;) {
        xQueueReceive(q_uart, &m, portMAX_DELAY);
        PRINTF("[consumidor] P%d #%d dato=%d pendientes=%d\r\n",
               (int)m.producer, (int)m.seq, (int)m.value,
               (int)uxQueueMessagesWaiting(q_data));
    }
}

/* ---------------- Botón derecho: 0-1-2-3 productores ---------------- */
static void button_task(void *arg)
{
    (void)arg;

    for (;;) {
        xSemaphoreTake(sem_button, portMAX_DELAY);   /* espera el aviso de la ISR */

        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));      /* antirrebotes: dejamos pasar los rebotes */
        xSemaphoreTake(sem_button, 0);               /* descarta avisos generados por los rebotes */

        if (((GPIOC->PDIR >> BTN_RIGHT_PIN) & 1u) == 0) {   /* sigue pulsado: pulsación válida */
            nprod_next();
            xTaskNotifyGive(h_lcd);
        }
    }
}

/* ---------------- main ---------------- */
int main(void)
{
    BOARD_InitPins();
    BOARD_BootClockRUN();
    BOARD_InitDebugConsole();

    irclk_ini();
    lcd_ini();
    led_green_init();

    /* Objetos IPC: se crean antes de habilitar la interrupción del botón */
    q_data     = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
    q_uart     = xQueueCreate(UART_QUEUE_LEN, sizeof(msg_t));
    sem_button = xSemaphoreCreateBinary();
    mtx_nprod  = xSemaphoreCreateMutex();
    configASSERT(q_data != NULL && q_uart != NULL &&
                 sem_button != NULL && mtx_nprod != NULL);

    button_right_init();

    for (uintptr_t id = 1; id <= MAX_PRODUCERS; id++)
        xTaskCreate(producer_task, "prod", 128, (void *)id, tskIDLE_PRIORITY + 1, NULL);

    xTaskCreate(consumer_get_task,  "A_get",  128, NULL, tskIDLE_PRIORITY + 2, NULL);
    xTaskCreate(consumer_led_task,  "B_led",   96, NULL, tskIDLE_PRIORITY + 2, &h_led);
    xTaskCreate(consumer_lcd_task,  "C_lcd",  192, NULL, tskIDLE_PRIORITY + 2, &h_lcd);
    xTaskCreate(consumer_uart_task, "D_uart", 320, NULL, tskIDLE_PRIORITY + 2, NULL);
    xTaskCreate(button_task,        "btn",     96, NULL, tskIDLE_PRIORITY + 3, NULL);

    vTaskStartScheduler();

    for (;;) ;               /* no debería llegar aquí (falta de heap) */
}