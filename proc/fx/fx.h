#include <stdint.h>

/* Maksimalan broj izlaznih kanala FX modula: CH0..CH5 */
#define FX_MAX_OUTPUT_CHANNELS 6
typedef struct
{
    uint32_t on;
    uint32_t mute;
    uint32_t outputChannelMask;
    uint32_t schn[FX_MAX_OUTPUT_CHANNELS];
} FX_ControlPanel;

void FX_init(FX_ControlPanel* controlsInit);
void FX_processBlock();
void FX_setControlValue(uint32_t idx, uint8_t value);
