/*
 * Productor / consumidor multihilo con FreeRTOS en la FRDM-KL46Z
 * Ampliación de la P4: PWM en el LED rojo según el sensor de luz (ADC)
 *
 *  - 0/1 productor (activo según el botón derecho, SW1 = PTC3).
 *    El productor lee el sensor de luz (ADC0_SE3, PTE22) y manda la lectura por la cola.
 *  - Consumidor repartido en 5 hilos:
 *      A: coge el dato de la cola de mensajes y lo reparte
 *      B: parpadea el LED verde al empezar a procesar cada dato
 *      C: actualiza el LCD  [nº productores][mensajes pendientes]
 *      D: escribe el dato por UART0 (OpenSDA, 115200 8N1)
 *      E: (NUEVO) ajusta el PWM del LED rojo (PTE29, TPM0_CH2) según la luz
 *
 * IPC usado :
 *  - Colas de mensajes:     productor -> A, A -> D, A -> E (cola de 1 elemento, siempre el último dato)
 *  - Task notifications:    A -> B, A -> C, productor -> C, botón -> C
 *  - Semáforo binario:      ISR del botón -> tarea del botón
 *  - Mutex:                 protege el nº de productores activos (variable compartida)
 */
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#include "MKL46Z4.h"
#include "board.h"
#include "pin_mux.h"
#include "clock_config.h"
#include "fsl_debug_console.h"
#include "fsl_clock.h"
#include "fsl_port.h"
#include "fsl_adc16.h"
#include "fsl_tpm.h"

#include "lcd.h"

/* Reloj interno de referencia necesario para el LCD */
static void irclk_ini(void)
{
    MCG->C1 |= MCG_C1_IRCLKEN_MASK | MCG_C1_IREFSTEN_MASK;
    MCG->C2 &= ~MCG_C2_IRCS_MASK;   /* 0 = IRC lento (32 kHz) */
}

/* ---------------- Parámetros ---------------- */
#define MAX_PRODUCERS    1      /* ahora solo 0/1 productor */
#define QUEUE_LEN        20
#define UART_QUEUE_LEN   8
#define PROD_PERIOD_MS   300    /* "tiempo de obtener" cada dato (+100 ms * id) */
#define CONS_PROC_MS     200    /* tiempo "procesando" cada dato */
#define LED_BLINK_MS     100
#define DEBOUNCE_MS      30

/* LED verde = PTD5 (activo a nivel bajo), botón derecho SW1 = PTC3 */
#define LED_GREEN_PIN    5
#define BTN_RIGHT_PIN    3

/* LED rojo = PTE29 (activo a nivel bajo) -> TPM0_CH2 (ALT3) */
#define LED_RED_PORT     PORTE
#define LED_RED_PIN      29U
#define PWM_TPM          TPM0
#define PWM_CHANNEL      kTPM_Chnl_2
#define PWM_FREQ_HZ      1000U
#define PWM_PRESCALER    kTPM_Prescale_Divide_16
#define PWM_PRESCALER_N  16U

/* Sensor de luz = PTE22 -> ADC0_SE3 (verificar en el esquemático) */
#define LIGHT_PORT       PORTE
#define LIGHT_PIN        22U
#define LIGHT_ADC        ADC0
#define LIGHT_ADC_CH     3U
#define LIGHT_ADC_GROUP  0U

/* Calibración (lecturas de 12 bits, 0..4095).
 * DARK  = lectura con el sensor tapado  -> LED al 100 %
 * BRIGHT = lectura con mucha luz         -> LED al 0 %
 * La fórmula vale tanto si DARK > BRIGHT como si DARK < BRIGHT.
 * AJUSTAR con las lecturas que salen por la UART. */
#define LIGHT_RAW_DARK   3650
#define LIGHT_RAW_BRIGHT 1500   /* luz ambiente normal: por encima de esta claridad el LED se apaga */

/* ---------------- Tipos y variables globales ---------------- */
typedef struct {
    uint8_t  producer;   /* id del productor (1) */
    uint32_t seq;        /* nº de dato de ese productor */
    uint32_t value;      /* lectura cruda del ADC (sensor de luz) */
} msg_t;

static QueueHandle_t     q_data;       /* productor -> hilo A */
static QueueHandle_t     q_uart;       /* hilo A -> hilo D */
static QueueHandle_t     q_pwm;        /* hilo A -> hilo E (1 elemento, se sobrescribe) */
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

static void nprod_next(void)             /* 0 -> 1 -> 0 ... */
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

/* LED rojo con PWM (TPM0 canal 2). Activo a nivel bajo -> kTPM_LowTrue:
 * el "duty" es el porcentaje de tiempo con el LED encendido. */
static void led_red_pwm_init(void)
{
    tpm_config_t               cfg;
    tpm_chnl_pwm_signal_param_t ch;

    CLOCK_EnableClock(kCLOCK_PortE);
    PORT_SetPinMux(LED_RED_PORT, LED_RED_PIN, kPORT_MuxAlt3);   /* TPM0_CH2 */

    CLOCK_SetTpmClock(1U);                       /* fuente del TPM: PLL/FLL (como en simple_pwm) */

    TPM_GetDefaultConfig(&cfg);
    cfg.prescale = PWM_PRESCALER;
    TPM_Init(PWM_TPM, &cfg);

    memset(&ch, 0, sizeof(ch));
    ch.chnlNumber       = PWM_CHANNEL;
    ch.level            = kTPM_LowTrue;
    ch.dutyCyclePercent = 0U;                    /* empieza apagado */

    TPM_SetupPwm(PWM_TPM, &ch, 1U, kTPM_EdgeAlignedPwm, PWM_FREQ_HZ,
                 CLOCK_GetFreq(kCLOCK_PllFllSelClk) / PWM_PRESCALER_N);
    TPM_StartTimer(PWM_TPM, kTPM_SystemClock);
}

static inline void led_red_set_duty(uint8_t percent)
{
    TPM_UpdatePwmDutycycle(PWM_TPM, PWM_CHANNEL, kTPM_EdgeAlignedPwm, percent);
}

/* Sensor de luz: ADC16 en modo software trigger, 12 bits */
static void light_sensor_init(void)
{
    adc16_config_t cfg;

    CLOCK_EnableClock(kCLOCK_PortE);
    PORT_SetPinMux(LIGHT_PORT, LIGHT_PIN, kPORT_PinDisabledOrAnalog);

    ADC16_GetDefaultConfig(&cfg);
    cfg.resolution = kADC16_ResolutionSE12Bit;
    ADC16_Init(LIGHT_ADC, &cfg);
    ADC16_EnableHardwareTrigger(LIGHT_ADC, false);

    if (ADC16_DoAutoCalibration(LIGHT_ADC) != kStatus_Success) {
        PRINTF("ADC: fallo en la autocalibracion\r\n");
    }
}

/* Lectura bloqueante (una conversión dura unos pocos microsegundos).
 * Solo la llama el productor; con más productores habría que protegerla con un mutex. */
static uint16_t light_read(void)
{
    adc16_channel_config_t ch;

    memset(&ch, 0, sizeof(ch));
    ch.channelNumber                        = LIGHT_ADC_CH;
    ch.enableInterruptOnConversionCompleted = false;

    ADC16_SetChannelConfig(LIGHT_ADC, LIGHT_ADC_GROUP, &ch);
    while (0U == (kADC16_ChannelConversionDoneFlag &
                  ADC16_GetChannelStatusFlags(LIGHT_ADC, LIGHT_ADC_GROUP))) {
    }
    return (uint16_t)ADC16_GetChannelConversionValue(LIGHT_ADC, LIGHT_ADC_GROUP);
}

/* Poca luz -> duty alto; mucha luz -> duty bajo (0..100 %).
 * Curva cuadrática: el ojo no percibe el brillo de forma lineal, así el LED
 * se mantiene tenue con claridad media y sube con fuerza solo cuando oscurece. */
static uint8_t light_to_duty(uint32_t raw)
{
    int32_t span = (int32_t)LIGHT_RAW_DARK - (int32_t)LIGHT_RAW_BRIGHT;
    int32_t d    = (((int32_t)raw - (int32_t)LIGHT_RAW_BRIGHT) * 100) / span;

    if (d < 0)   d = 0;
    if (d > 100) d = 100;

    return (uint8_t)((d * d) / 100);
}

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

/* ---------------- Productor ---------------- */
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
        m.value    = light_read();           /* lectura del sensor de luz */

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
        xQueueOverwrite(q_pwm, &m.value);    /* dato para el PWM (siempre el último) */

        vTaskDelay(pdMS_TO_TICKS(CONS_PROC_MS));   /* simula el procesamiento */
    }
}

/* B: LED verde */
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
        PRINTF("[consumidor] P%d #%d luz=%d duty=%d%% pendientes=%d\r\n",
               (int)m.producer, (int)m.seq, (int)m.value,
               (int)light_to_duty(m.value),
               (int)uxQueueMessagesWaiting(q_data));
    }
}

/* E: PWM del LED rojo.
 * Si no hay productores activos el LED se apaga (también si llega un dato rezagado). */
static void consumer_pwm_task(void *arg)
{
    uint32_t raw;
    (void)arg;

    for (;;) {
        xQueueReceive(q_pwm, &raw, portMAX_DELAY);

        uint8_t duty = (nprod_get() == 0) ? 0u : light_to_duty(raw);
        led_red_set_duty(duty);
    }
}

/* ---------------- Botón derecho: 0-1 productores ---------------- */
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

            if (nprod_get() == 0) {                  /* sin productores: despierta a E para apagar el LED */
                uint32_t wake = 0;
                xQueueOverwrite(q_pwm, &wake);
            }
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
    led_red_pwm_init();
    light_sensor_init();

    /* Objetos IPC: se crean antes de habilitar la interrupción del botón */
    q_data     = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
    q_uart     = xQueueCreate(UART_QUEUE_LEN, sizeof(msg_t));
    q_pwm      = xQueueCreate(1, sizeof(uint32_t));
    sem_button = xSemaphoreCreateBinary();
    mtx_nprod  = xSemaphoreCreateMutex();
    configASSERT(q_data != NULL && q_uart != NULL && q_pwm != NULL &&
                 sem_button != NULL && mtx_nprod != NULL);

    button_right_init();

    for (uintptr_t id = 1; id <= MAX_PRODUCERS; id++)
        xTaskCreate(producer_task, "prod", 128, (void *)id, tskIDLE_PRIORITY + 1, NULL);

    xTaskCreate(consumer_get_task,  "A_get",  128, NULL, tskIDLE_PRIORITY + 2, NULL);
    xTaskCreate(consumer_led_task,  "B_led",   96, NULL, tskIDLE_PRIORITY + 2, &h_led);
    xTaskCreate(consumer_lcd_task,  "C_lcd",  192, NULL, tskIDLE_PRIORITY + 2, &h_lcd);
    xTaskCreate(consumer_uart_task, "D_uart", 320, NULL, tskIDLE_PRIORITY + 2, NULL);
    xTaskCreate(consumer_pwm_task,  "E_pwm",   96, NULL, tskIDLE_PRIORITY + 2, NULL);
    xTaskCreate(button_task,        "btn",     96, NULL, tskIDLE_PRIORITY + 3, NULL);

    vTaskStartScheduler();

    for (;;) ;               /* no debería llegar aquí (falta de heap) */
}
