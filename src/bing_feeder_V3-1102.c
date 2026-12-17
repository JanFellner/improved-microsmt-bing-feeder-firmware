// ============================================================
//  Bing Feeder - 8mm / 12/16/24mm - V3.5 - 120ms
//  VARIANT (set as compiler preprocessor define):
//    FEEDER_8MM        : 8mm feeder,        PA3 count 1..2
//    FEEDER_12_16_24MM : 12/16/24mm feeder, PA3 count 1..6
//  STM32F103C8T6
//  FUNCTION:
//    - Sprocket start: PA5 rising edge (external trigger)
//                    or short press on PA4 (< 1 s)
//    - Sprocket stop : PA3 rising edge, with blanking period (120ms)
//    - PA4 : polled by SysTick timer (every 5 ms), state machine,
//            software debounce (50 ms), min. trigger interval (300 ms)
//    - PA4 long press (3 s) : steps PA3 count value
//            (PA3_COUNT_MIN..PA3_COUNT_MAX, wraps around), stored in Flash,
//            takes effect immediately; LED goes off on key press, after 3 s
//            (key still held) LED blinks the new value (n blinks = value n)
//    - Power-up : LED blinks the stored PA3 count value
//    - Counting logic : stops sprocket motor when PA3 count >= stored value
//    - Blanking : prevents false stop triggers for 120ms after start
//    - Worm motor : starts with sprocket motor, runs X * WORM_RUN_FACTOR_PCT / 100
//            (X = measured sprocket motor run time)
//    - Stall protection : no PA3 pulse within SPROCKET_PULSE_TIMEOUT after
//            start / last pulse -> both motors braked, feeder BLOCKED,
//            LED blinks permanently, all triggers ignored until power cycle
//  Note: PA3, PA4, PA5 use external pull-up resistors (no internal pull-up)
// ============================================================

#include "stm32f10x.h"   // CMSIS device header (no Standard Peripheral Library needed)
#include <stdint.h>

// ===== Register-level helpers (replace ST Standard Peripheral Library) =====
// Builds with CMSIS-Core 5 and 6; only CMSIS CORE + Device Startup are required.
#define PIN(n)              ((uint16_t)(1U << (n)))

static inline void    gpio_set(GPIO_TypeDef *port, uint16_t pins)   { port->BSRR = pins; }
static inline void    gpio_reset(GPIO_TypeDef *port, uint16_t pins) { port->BRR  = pins; }
static inline uint8_t gpio_read(GPIO_TypeDef *port, uint16_t pin)   { return (port->IDR & pin) ? 1U : 0U; }
static inline uint8_t gpio_read_out(GPIO_TypeDef *port, uint16_t pin) { return (port->ODR & pin) ? 1U : 0U; }

// Configure one pin: mode = 4-bit CNF/MODE value of CRL/CRH
#define GPIO_CFG_OUT_PP_50MHZ   0x3U    // CNF=00 (push-pull), MODE=11 (50 MHz)
#define GPIO_CFG_IN_FLOATING    0x4U    // CNF=01 (floating input), MODE=00
static void gpio_config_pin(GPIO_TypeDef *port, uint8_t pin, uint32_t cfg)
{
    volatile uint32_t *cr = (pin < 8U) ? &port->CRL : &port->CRH;
    uint32_t shift = (uint32_t)(pin & 7U) * 4U;
    *cr = (*cr & ~(0xFUL << shift)) | (cfg << shift);
}

// Flash (STM32F1 reference manual RM0008, chapter "Embedded Flash memory")
static void flash_unlock(void)
{
    if (FLASH->CR & FLASH_CR_LOCK)
    {
        FLASH->KEYR = FLASH_KEY1;
        FLASH->KEYR = FLASH_KEY2;
    }
}
static void flash_lock(void)          { FLASH->CR |= FLASH_CR_LOCK; }
static void flash_wait_busy(void)     { while (FLASH->SR & FLASH_SR_BSY); }
static uint8_t flash_take_error(void) // returns 1 on error, clears status flags
{
    uint32_t sr = FLASH->SR;
    FLASH->SR = FLASH_SR_EOP | FLASH_SR_PGERR | FLASH_SR_WRPRTERR;
    return (sr & (FLASH_SR_PGERR | FLASH_SR_WRPRTERR)) ? 1U : 0U;
}

// ===== Feeder variant =====
#if defined(FEEDER_8MM) && defined(FEEDER_12_16_24MM)
    #error "Define only one of FEEDER_8MM / FEEDER_12_16_24MM"
#elif defined(FEEDER_8MM)
    #define PA3_COUNT_MAX   2               // PA3 count maximum (8mm)
#elif defined(FEEDER_12_16_24MM)
    #define PA3_COUNT_MAX   6               // PA3 count maximum (12/16/24mm)
#else
    #error "Define FEEDER_8MM or FEEDER_12_16_24MM (compiler preprocessor symbols)"
#endif

// ===== Compiler optimization control =====
#if defined(__ARMCC_VERSION) && (__ARMCC_VERSION >= 6010050)
    #define NO_OPTIMIZE __attribute__((optnone))
#else
    #define NO_OPTIMIZE
#endif

// ===== Macro definitions =====
#define PA4_SCAN_INTERVAL   5    // PA4 scan interval (ms)
#define PA4_DEBOUNCE_COUNT  10   // Debounce count (10 * 5 ms = 50 ms)
#define PA4_MIN_INTERVAL    300  // Minimum trigger interval (ms)
#define BLANKING_TIME       120  // Blanking time (ms)
#define START_PULSE_TIME    5000 // Worm motor start pulse time (ms) - 5 s
#define LED_FLASH_INTERVAL  100  // LED flash interval (ms) - 100 ms fast flash (5 Hz)
#define LED_COUNT_BLINK_TIME 400 // LED on/off time when blinking a value (ms)

// ===== Worm motor run time =====
#define WORM_RUN_FACTOR_PCT  200   // Worm motor run time = sprocket motor run time X * factor / 100 (200 = 2.0x)
#define WORM_MAX_RUN_TIME    20000 // Safety limit for worm motor total run time (ms)

// ===== Sprocket motor stall protection =====
// Max. time the sprocket motor may run without a valid PA3 (sprocket sensor) pulse.
// Measured from sprocket start and restarted on every counted PA3 pulse.
// On timeout: both motors braked, feeder locked (BLOCKED), LED blinks permanently
// until power cycle. Must be larger than BLANKING_TIME + normal pulse interval.
#define SPROCKET_PULSE_TIMEOUT  2000 // ms
#define BLOCKED_BLINK_TIME      250  // LED on/off time in BLOCKED state (ms)

#if SPROCKET_PULSE_TIMEOUT <= BLANKING_TIME
    #error "SPROCKET_PULSE_TIMEOUT must be larger than BLANKING_TIME"
#endif

// ===== Key press duration macros =====
#define SHORT_PRESS_TIME    1000 // Short press threshold 1 s
#define LONG_PRESS_TIME     3000 // Long press threshold 3 s  <- only change here (changed from 4000 to 3000)

// ===== Flash storage macros =====
#define FLASH_PAGE_SIZE     1024            // STM32F103C8T6 page size 1 KB
#define FLASH_USER_ADDR     0x0800FC00      // User data address (start of last page)
#define FLASH_USER_END      0x0800FFFF      // User data end address
#define FLASH_MAGIC_NUMBER  0xA5A5A5A5      // Magic number, indicates whether initialized
#define PA3_COUNT_MIN       1               // PA3 count minimum
#define PA3_COUNT_DEFAULT   1               // PA3 count default (Flash not initialized)

// ===== User data structure =====
typedef struct
{
    uint32_t magic;         // Magic number, indicates whether initialized
    uint8_t  pa3CountValue; // PA3 count value (PA3_COUNT_MIN..PA3_COUNT_MAX)
    uint8_t  reserved[3];   // Padding for alignment
} UserConfig_t;

// ===== Global variables =====
volatile uint8_t encoderMute = 0;        // 1=blanking active, 0=allowed
volatile uint32_t sysTickCounter = 0;    // SysTick counter for delay
volatile uint8_t pa4KeyPressed = 0;      // PA4 short press event flag
volatile uint32_t pa4TriggerMute = 0;    // PA4 trigger cooldown timer (300 ms)
volatile uint32_t ledFlashCounter = 0;   // LED flash counter

// ===== Additional variables =====
volatile uint8_t pa4PressFlag = 0;       // PA4 key pressed flag (for long press detection)
volatile uint32_t pa4PressTime = 0;      // PA4 key press duration (ms)
volatile uint8_t pa3TriggerCount = 0;    // PA3 trigger count
volatile uint8_t pa3CountEnabled = 0;    // PA3 counting enabled

// ===== Long press config change variables =====
volatile uint8_t longPressTriggered = 0; // Long press triggered flag (handled in main loop)
volatile uint8_t ledFlashPending = 0;    // LED flash pending flag
volatile uint8_t ledFlashCount = 0;      // Number of flashes remaining
volatile uint16_t ledFlashInterval = 0;  // Flash interval
volatile uint8_t ledFlashState = 0;      // Current flash state (0=waiting to start, 1=on, 2=off)
volatile uint16_t ledFlashTimer = 0;     // Flash timer

// ===== Sprocket/worm motor run time measurement =====
volatile uint32_t msTicks = 0;           // Free-running ms counter (SysTick)
volatile uint8_t  sprocketRunning = 0;      // 1=sprocket motor running
volatile uint32_t sprocketStartTick = 0;    // msTicks at sprocket motor start
volatile uint32_t sprocketRunTime = 0;       // Last measured sprocket motor run time X (ms)
volatile uint8_t  wormStopPending = 0;    // 1=worm motor running on, stop when wormRemaining reaches 0
volatile uint32_t wormRemaining = 0;      // Remaining worm motor run-on time after sprocket motor stop (ms)

// ===== Stall protection =====
volatile uint32_t sprocketPulseTimer = 0; // ms since sprocket start / last counted PA3 pulse
volatile uint8_t  feederBlocked = 0;      // 1=stall detected, motors off, locked until power cycle

// ===== User configuration (read from Flash or defaults) =====
UserConfig_t g_userConfig;

// ===== Function declarations =====
void PA4_Key_Scan(void);
uint8_t Flash_ReadConfig(void);
void Flash_SaveConfig(void);
void Flash_ErasePage(uint32_t pageAddress);
void Flash_WriteData(uint32_t address, uint32_t data);
void LED_Indicate_PA3Count(void);
void Process_LongPress(void);
void Process_LED_Flash(void);
void Start_LED_Flash(uint8_t count, uint16_t interval);
void Sprocket_Start(void);
void Sprocket_Stop(void);
void Worm_Run(void);
void Worm_Brake(void);
void Feeder_Block(void);

// ===== SysTick interrupt (1ms interval) =====
void SysTick_Handler(void)
{
    msTicks++;

    // Sprocket motor stall protection: no PA3 pulse within SPROCKET_PULSE_TIMEOUT
    if (sprocketRunning && !feederBlocked)
    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (sprocketRunning && !feederBlocked)
        {
            sprocketPulseTimer++;
            if (sprocketPulseTimer >= SPROCKET_PULSE_TIMEOUT)
            {
                Feeder_Block();
            }
        }
        __set_PRIMASK(primask);
    }

    // BLOCKED state: LED blinks permanently
    if (feederBlocked)
    {
        static uint32_t blockedBlinkTimer = 0;
        if (++blockedBlinkTimer >= BLOCKED_BLINK_TIME)
        {
            blockedBlinkTimer = 0;
            if (gpio_read_out(GPIOB, PIN(5)))
                gpio_reset(GPIOB, PIN(5));  // LED on
            else
                gpio_set(GPIOB, PIN(5));    // LED off
        }
    }

    // Worm motor run-on countdown (stop after X * factor)
    if (wormStopPending)
    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (wormStopPending)
        {
            if (wormRemaining > 0) wormRemaining--;
            if (wormRemaining == 0)
            {
                wormStopPending = 0;
                Worm_Brake();
            }
        }
        __set_PRIMASK(primask);
    }
    
    if (sysTickCounter > 0) sysTickCounter--;
    
    // PA4 trigger cooldown countdown
    if (pa4TriggerMute > 0) pa4TriggerMute--;
    
    // LED flash timer (for fast flashing)
    if (ledFlashCounter > 0) ledFlashCounter--;
    
    // LED flash state machine timer
    if (ledFlashPending && ledFlashTimer > 0)
    {
        ledFlashTimer--;
    }
    
    // PA4 key press duration timing
    if (pa4PressFlag)
    {
        pa4PressTime++;
        
        // ===== Long press detection (only set flag in ISR, no delay operations) =====
        if (pa4PressTime >= LONG_PRESS_TIME && !longPressTriggered)
        {
            longPressTriggered = 1;  // Set flag, handled in main loop
            pa4PressFlag = 0;        // Stop timing
        }
    }
    
    // PA4 key scan (executed every 5 ms)
    static uint32_t scanCounter = 0;
    scanCounter++;
    if (scanCounter >= PA4_SCAN_INTERVAL)
    {
        scanCounter = 0;
        PA4_Key_Scan();
    }
}

// ===== SysTick initialization =====
void SysTick_Init(void)
{
    if (SysTick_Config(SystemCoreClock / 1000))
        while (1);
    NVIC_SetPriority(SysTick_IRQn, 0x0F);
}

// ===== SysTick-based delay (in ms) =====
void delay_ms_exact(uint32_t ms)
{
    sysTickCounter = ms;
    while (sysTickCounter != 0);
}

// ===== SysTick-based delay with LED flashing (for start pulse) =====
void delay_ms_with_flash(uint32_t ms)
{
    uint32_t remaining = ms;
    uint8_t ledState = 0;
    
    // Initial state: LED off
    gpio_set(GPIOB, PIN(5));
    
    while (remaining > 0)
    {
        // Toggle LED state every LED_FLASH_INTERVAL ms
        if (ledFlashCounter == 0)
        {
            ledState = !ledState;
            if (ledState)
            {
                gpio_reset(GPIOB, PIN(5));  // PB5 low -> LED on
            }
            else
            {
                gpio_set(GPIOB, PIN(5));    // PB5 high -> LED off
            }
            ledFlashCounter = LED_FLASH_INTERVAL;
        }
        
        // Wait 1 ms
        sysTickCounter = 1;
        while (sysTickCounter != 0);
        remaining--;
    }
    
    // After delay, restore LED to off state
    gpio_set(GPIOB, PIN(5));
}

// ===== Flash: erase page =====
void Flash_ErasePage(uint32_t pageAddress)
{
    uint8_t error;
    
    flash_unlock();
    flash_wait_busy();
    FLASH->CR |= FLASH_CR_PER;          // Page erase
    FLASH->AR  = pageAddress;
    FLASH->CR |= FLASH_CR_STRT;
    flash_wait_busy();
    FLASH->CR &= ~FLASH_CR_PER;
    error = flash_take_error();
    flash_lock();
    
    if (error)
    {
        // Erase failed, error handling can be added here
        while(1);
    }
}

// ===== Flash: write 32-bit word (STM32F1 programs 16 bit at a time) =====
void Flash_WriteData(uint32_t address, uint32_t data)
{
    uint8_t error;
    
    flash_unlock();
    flash_wait_busy();
    FLASH->CR |= FLASH_CR_PG;           // Programming
    *(volatile uint16_t *)address = (uint16_t)(data & 0xFFFFU);
    flash_wait_busy();
    error = flash_take_error();
    if (!error)
    {
        *(volatile uint16_t *)(address + 2U) = (uint16_t)(data >> 16);
        flash_wait_busy();
        error = flash_take_error();
    }
    FLASH->CR &= ~FLASH_CR_PG;
    flash_lock();
    
    if (error)
    {
        // Write failed, error handling can be added here
        while(1);
    }
}

// ===== Flash: read configuration =====
uint8_t Flash_ReadConfig(void)
{
    // Read configuration from Flash address
    uint32_t magic = *(uint32_t*)FLASH_USER_ADDR;
    
    // Check whether magic number is correct
    if (magic == FLASH_MAGIC_NUMBER)
    {
        // Magic number correct, read configuration data
        UserConfig_t* pConfig = (UserConfig_t*)FLASH_USER_ADDR;
        g_userConfig = *pConfig;
        
        // Verify count value is within valid range
        if (g_userConfig.pa3CountValue < PA3_COUNT_MIN || 
            g_userConfig.pa3CountValue > PA3_COUNT_MAX)
        {
            // Invalid value, use default
            g_userConfig.pa3CountValue = PA3_COUNT_DEFAULT;
            return 0;
        }
        return 1;  // Read successful
    }
    else
    {
        // Not initialized, use defaults
        g_userConfig.magic = FLASH_MAGIC_NUMBER;
        g_userConfig.pa3CountValue = PA3_COUNT_DEFAULT;
        g_userConfig.reserved[0] = 0;
        g_userConfig.reserved[1] = 0;
        g_userConfig.reserved[2] = 0;
        return 0;  // Not initialized
    }
}

// ===== Flash: save configuration =====
void Flash_SaveConfig(void)
{
    // Update magic number
    g_userConfig.magic = FLASH_MAGIC_NUMBER;
    
    // Erase entire page
    Flash_ErasePage(FLASH_USER_ADDR);
    
    // Write configuration data (word by word)
    Flash_WriteData(FLASH_USER_ADDR + 0, g_userConfig.magic);
    Flash_WriteData(FLASH_USER_ADDR + 4, g_userConfig.pa3CountValue);
    // Reserved field need not be written, since it is initialized to 0
}

// ===== LED indicates PA3 count value (slow indication at power-up) =====
void LED_Indicate_PA3Count(void)
{
    uint8_t i;
    uint8_t count = g_userConfig.pa3CountValue;
    
    // LED off
    gpio_set(GPIOB, PIN(5));
    delay_ms_exact(500);
    
    // Blink 'count' times, LED_COUNT_BLINK_TIME on / off
    for (i = 0; i < count; i++)
    {
        gpio_reset(GPIOB, PIN(5));  // LED on
        delay_ms_exact(LED_COUNT_BLINK_TIME);
        gpio_set(GPIOB, PIN(5));    // LED off
        if (i < count - 1)
        {
            delay_ms_exact(LED_COUNT_BLINK_TIME);
        }
    }
    
    // Extra delay so the user can see it clearly
    delay_ms_exact(500);
}

// ===== Start LED flashing (processed in main loop) =====
void Start_LED_Flash(uint8_t count, uint16_t interval)
{
    ledFlashCount = count;
    ledFlashInterval = interval;
    ledFlashState = 0;          // Waiting to start
    ledFlashTimer = 0;
    ledFlashPending = 1;
}

// ===== Process LED flash state machine (called in main loop) =====
void Process_LED_Flash(void)
{
    if (!ledFlashPending || feederBlocked)
        return;
    
    switch (ledFlashState)
    {
        case 0:  // Waiting to start
            gpio_set(GPIOB, PIN(5));  // Ensure LED off
            ledFlashTimer = 200;              // Initial wait 200 ms
            ledFlashState = 1;
            break;
            
        case 1:  // LED on
            if (ledFlashTimer == 0)
            {
                gpio_reset(GPIOB, PIN(5));  // LED on
                ledFlashTimer = ledFlashInterval;
                ledFlashState = 2;
            }
            break;
            
        case 2:  // LED off
            if (ledFlashTimer == 0)
            {
                gpio_set(GPIOB, PIN(5));    // LED off
                ledFlashCount--;
                
                if (ledFlashCount > 0)
                {
                    ledFlashTimer = ledFlashInterval;
                    ledFlashState = 1;  // Continue with next flash
                }
                else
                {
                    ledFlashPending = 0;  // Flashing complete
                    ledFlashState = 0;
                    gpio_set(GPIOB, PIN(5));  // Ensure LED off
                }
            }
            break;
    }
}

// ===== PA4 key scan function (timer polling) =====
void PA4_Key_Scan(void)
{
    static uint8_t debounceCounter = 0;
    static uint8_t lastStableState = 0;
    static uint8_t lastKeyState = 0;  // Previous confirmed state
    
    uint8_t currentState = gpio_read(GPIOA, PIN(4));
    
    // Debounce: current state equals stable state
    if (currentState == lastStableState)
    {
        if (debounceCounter < PA4_DEBOUNCE_COUNT)
        {
            debounceCounter++;
            if (debounceCounter >= PA4_DEBOUNCE_COUNT)
            {
                // Stable state confirmed
                // Detect falling edge: previously high, now low (key pressed)
                if ((lastKeyState == 1U) && (currentState == 0U))
                {
                    // Key pressed, start timing
                    pa4PressFlag = 1;
                    pa4PressTime = 0;
                    
                    // LED off while key is held (cancel running blink sequence)
                    ledFlashPending = 0;
                    if (!feederBlocked) gpio_set(GPIOB, PIN(5));
                }
                
                // Detect rising edge: previously low, now high (key released)
                if ((lastKeyState == 0U) && (currentState == 1U))
                {
                    // Key released
                    if (pa4PressFlag)
                    {
                        pa4PressFlag = 0;
                        
                        // If short press (< 1 s) and long press not triggered
                        if (!longPressTriggered && pa4PressTime < SHORT_PRESS_TIME)
                        {
                            // ===== Short press < 1 s: manual feed (start sprocket motor) =====
                            pa4KeyPressed = 1;
                        }
                    }
                    // Long press already set longPressTriggered flag in SysTick
                }
                
                // Update previous confirmed state
                lastKeyState = currentState;
            }
        }
    }
    else
    {
        // State changed, reset counter
        debounceCounter = 0;
        lastStableState = currentState;
    }
}

// ===== Process long press config change (called in main loop) =====
void Process_LongPress(void)
{
    if (longPressTriggered)
    {
        longPressTriggered = 0;  // Clear flag

        if (feederBlocked) return;  // No config change while blocked

        // ===== Step PA3 count value (MIN..MAX, wraps around) =====
        if (g_userConfig.pa3CountValue >= PA3_COUNT_MAX)
        {
            g_userConfig.pa3CountValue = PA3_COUNT_MIN;
        }
        else
        {
            g_userConfig.pa3CountValue++;
        }
        
        // Save to Flash
        Flash_SaveConfig();
        
        // Reset PA3 count
        pa3TriggerCount = 0;
        pa3CountEnabled = 0;
        
        // If sprocket motor is running, stop it
        if (sprocketRunning)
        {
            Sprocket_Stop();
        }
        
        // ===== LED blinks new value (n blinks = value n) =====
        Start_LED_Flash(g_userConfig.pa3CountValue, LED_COUNT_BLINK_TIME);
    }
}

// ===== GPIO configuration =====
void GPIO_Config(void)
{
    uint8_t pin;
    
    // Clocks for GPIOA, GPIOB and AFIO (needed for EXTI line mapping)
    RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPBEN | RCC_APB2ENR_AFIOEN;

    // PA8, PA12 as worm motor drive outputs
    gpio_config_pin(GPIOA, 8,  GPIO_CFG_OUT_PP_50MHZ);
    gpio_config_pin(GPIOA, 12, GPIO_CFG_OUT_PP_50MHZ);

    // PA6, PA7 as sprocket motor drive outputs (AIN1, AIN2)
    gpio_config_pin(GPIOA, 6, GPIO_CFG_OUT_PP_50MHZ);
    gpio_config_pin(GPIOA, 7, GPIO_CFG_OUT_PP_50MHZ);

    // PB5 as LED output (active low)
    gpio_config_pin(GPIOB, 5, GPIO_CFG_OUT_PP_50MHZ);

    // PA3, PA4, PA5 as inputs with EXTERNAL pull-up (floating input mode)
    // Internal pull-up resistors are disabled - use external pull-up resistors
    for (pin = 3; pin <= 5; pin++)
    {
        gpio_config_pin(GPIOA, pin, GPIO_CFG_IN_FLOATING);
    }

    // Initial worm motor outputs low
    gpio_reset(GPIOA, PIN(8) | PIN(12));
}

// ===== Worm motor run =====
void Worm_Run(void)
{
    gpio_set(GPIOA, PIN(12));  // worm motor IN1 high
    gpio_reset(GPIOA, PIN(8)); // worm motor IN2 low
}

// ===== Worm motor brake =====
void Worm_Brake(void)
{
    gpio_set(GPIOA, PIN(12) | PIN(8)); // brake (both high)
}

// ===== Sprocket motor start =====
void Sprocket_Start(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();                   // Atomic vs. stall check in SysTick
    
    if (!feederBlocked)                // Locked after stall: no restart until power cycle
    {
        sprocketPulseTimer = 0;        // Restart stall timeout
        gpio_set(GPIOA, PIN(6));   // AIN1 high
        gpio_reset(GPIOA, PIN(7)); // AIN2 low
        gpio_reset(GPIOB, PIN(5)); // LED on (active low)
        
        // Start worm motor together with sprocket motor, start run time measurement
        wormStopPending = 0;           // Cancel pending worm motor stop (new cycle)
        Worm_Run();
        if (!sprocketRunning)          // Measure from first start only
        {
            sprocketStartTick = msTicks;
            sprocketRunning = 1;
        }
        
        // Enable PA3 counting (count value read from Flash)
        pa3CountEnabled = 1;
        pa3TriggerCount = 0;           // Reset count
    }
    
    __set_PRIMASK(primask);
}

// ===== Sprocket motor stop =====
void Sprocket_Stop(void)
{
    gpio_set(GPIOA, PIN(6) | PIN(7)); // brake (AIN1 = AIN2 = high)
    gpio_set(GPIOB, PIN(5));              // LED off
    
    // Measure sprocket motor run time X, worm motor runs on until X * factor
    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (sprocketRunning)
        {
            uint32_t wormTotal;
            sprocketRunning = 0;
            sprocketRunTime = msTicks - sprocketStartTick;
            wormTotal = (sprocketRunTime * WORM_RUN_FACTOR_PCT) / 100;
            if (wormTotal > WORM_MAX_RUN_TIME) wormTotal = WORM_MAX_RUN_TIME;
            if (wormTotal > sprocketRunTime)
            {
                wormRemaining = wormTotal - sprocketRunTime;  // Worm motor already ran X together with sprocket motor
                wormStopPending = 1;
            }
            else
            {
                wormStopPending = 0;
                Worm_Brake();              // Factor <= 1: stop aux together with sprocket motor
            }
        }
        else if (!wormStopPending)
        {
            Worm_Brake();                  // Sprocket motor was not running: keep aux braked
        }
        __set_PRIMASK(primask);
    }
    
    // Reset PA3 count
    pa3TriggerCount = 0;
    pa3CountEnabled = 0;
}

// ===== Stall detected: stop both motors, lock feeder =====
// Called from SysTick with interrupts masked. Stays locked until power cycle.
void Feeder_Block(void)
{
    feederBlocked = 1;
    gpio_set(GPIOA, PIN(6) | PIN(7)); // Sprocket motor brake
    wormStopPending = 0;
    Worm_Brake();                                 // Worm motor brake
    sprocketRunning = 0;
    pa3TriggerCount = 0;
    pa3CountEnabled = 0;
    ledFlashPending = 0;                          // Cancel other LED sequences
    gpio_reset(GPIOB, PIN(5));            // LED on (blinking starts in SysTick)
}

// ===== EXTI configuration (PA3, PA5 - PA4 handled by timer scan) =====
void EXTI_Config(void)
{
    // Map EXTI3 and EXTI5 to port A (AFIO_EXTICR1 bits 15:12, AFIO_EXTICR2 bits 7:4)
    AFIO->EXTICR[0] &= ~AFIO_EXTICR1_EXTI3;
    AFIO->EXTICR[1] &= ~AFIO_EXTICR2_EXTI5;

    // PA3 (stop trigger) and PA5 (start trigger): rising edge, interrupt mode
    EXTI->FTSR &= ~(EXTI_FTSR_TR3 | EXTI_FTSR_TR5);
    EXTI->RTSR |=  (EXTI_RTSR_TR3 | EXTI_RTSR_TR5);
    EXTI->EMR  &= ~(EXTI_EMR_MR3  | EXTI_EMR_MR5);
    EXTI->PR    =  (EXTI_PR_PR3   | EXTI_PR_PR5);   // Clear stale pending flags
    EXTI->IMR  |=  (EXTI_IMR_MR3  | EXTI_IMR_MR5);

    // Priority 1 (higher than SysTick 0x0F), enable in NVIC
    NVIC_SetPriority(EXTI9_5_IRQn, 1);
    NVIC_EnableIRQ(EXTI9_5_IRQn);
    NVIC_SetPriority(EXTI3_IRQn, 1);
    NVIC_EnableIRQ(EXTI3_IRQn);

    // ---- PA4 handled by timer scan, no interrupt ----
}

// ===== Main program =====
int main(void)
{
    SystemInit();
    SysTick_Init();      // Start SysTick for all delay functions

    GPIO_Config();
    EXTI_Config();

    // ===== Read configuration from Flash =====
    Flash_ReadConfig();
    
    // At power-up, indicate current PA3 count value (slow flashing)
    LED_Indicate_PA3Count();

    // Initial state: sprocket motor stopped, LED off
    gpio_set(GPIOA, PIN(6) | PIN(7));
    gpio_set(GPIOB, PIN(5));    // PB5 high -> LED off
    gpio_set(GPIOA, PIN(12));
    gpio_set(GPIOA, PIN(8));

    // Start worm motor (auxiliary pulse, 5 s) - LED flashes fast
    Worm_Run();
    delay_ms_with_flash(START_PULSE_TIME);  // 5 s delay, LED flashes fast meanwhile
    Worm_Brake();

    while (1)
    {
        // ===== Process long press config change (non-blocking) =====
        Process_LongPress();
        
        // ===== Process LED flashing (non-blocking) =====
        Process_LED_Flash();
        
        // Handle PA4 key press event (short press)
        if (pa4KeyPressed)
        {
            pa4KeyPressed = 0;  // Clear flag
            
            // Check 300 ms cooldown
            if (pa4TriggerMute == 0)
            {
                if (encoderMute == 0)
                {
                    Sprocket_Start();
                    encoderMute = 1;
                    pa4TriggerMute = PA4_MIN_INTERVAL;  // 300 ms cooldown
                }
            }
        }
        
        // Blanking time = 120ms (debounce)
        if (encoderMute == 1)
        {
            delay_ms_exact(BLANKING_TIME);  // Wait 120ms using SysTick
            encoderMute = 0;
        }
    }
}

// ===== PA5 interrupt handler (start sprocket motor) =====
void EXTI9_5_IRQHandler(void)
{
    if (EXTI->PR & EXTI_PR_PR5)
    {
        if (encoderMute == 0)
        {
            Sprocket_Start();
            encoderMute = 1;      // Enter blanking period
        }
        EXTI->PR = EXTI_PR_PR5;       // Clear pending (write 1)
    }
}

// ===== PA3 interrupt handler (stop sprocket motor) =====
void EXTI3_IRQHandler(void)
{
    if (EXTI->PR & EXTI_PR_PR3)
    {
        // Only execute stop when not in blanking period
        if (encoderMute == 0)
        {
            if (pa3CountEnabled)
            {
                // Read count value from RAM (takes effect immediately)
                uint8_t requiredCount = g_userConfig.pa3CountValue;
                
                pa3TriggerCount++;
                sprocketPulseTimer = 0;  // Valid pulse: restart stall timeout

                // Set value reached, stop sprocket motor
                if (pa3TriggerCount >= requiredCount)
                {
                    Sprocket_Stop();
                    pa3TriggerCount = 0;
                    pa3CountEnabled = 0;
                }
            }
        }
        EXTI->PR = EXTI_PR_PR3;       // Clear pending (write 1)
    }
}
