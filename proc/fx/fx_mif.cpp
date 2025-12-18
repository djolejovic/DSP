#include "fx.h"
#include "haos_api.h"
#include <string>
#include <iostream>
#include <conio.h>
#include "colormod.h"

void __fg_call FX_processBrick();
void __fg_call FX_preKick(void* mif);
void __bg_call FX_background();

static uint8_t kbHits = 0;

/* 
 * Polja su 32-bitna, tako da .cfg offseti 0,1,2,3.. direktno upadaju
 * u on/mute/outputChannelMask/schn[n].
 */
static FX_ControlPanel fxMCV =
{
    1,          // on
    0,          // mute
    0x3F,       // outputChannelMask: CH0..CH5 aktivni
    { 0, 0, 0, 0, 0, 0 } // schn[0..5] – delay isključen po difoltu
};

HAOS_Mct_t fxMCT =
{
    FX_preKick,     // Pre-kick
    0,              // Post-kick
    0,              // Timer
    0,              // Frame
    FX_processBrick,// Brick
    0,              // AFAP
    FX_background,  // Background
    0,              // Post-malloc
    0               // Pre-malloc
};

HAOS_Mif_t fxMIF = { &fxMCV, &fxMCT };

void __fg_call FX_preKick(void* /*mif*/)
{
    FX_init(&fxMCV);
}

void __fg_call FX_processBrick()
{
    FX_processBlock();

    /* Validni kanali su zadati u MCV maski (CH0..CH5) */
    HAOS::setValidChannelMask(fxMCV.outputChannelMask);
}

void __bg_call FX_background()
{
    Color::Modifier def(Color::FG_DEFAULT);
    Color::Modifier grey(Color::FG_DARK_GRAY);

    if (_kbhit())
    {
        uint8_t key = static_cast<uint8_t>(_getch());

        if (key == '0' || key == '1')
        {
            uint8_t value = static_cast<uint8_t>(key - '0');

            switch (kbHits)
            {
            case 0:
                fxMCV.on = value;
                std::cout << grey << "FX On: " << static_cast<int>(value) << def;
                break;
            case 1:
                fxMCV.mute = value;
                std::cout << grey << "Mute: " << static_cast<int>(value) << def;
                break;
            default:
            {
                uint8_t schnIdx = kbHits - 2;
                if (schnIdx < FX_MAX_OUTPUT_CHANNELS)
                {
                    fxMCV.schn[schnIdx] = value;
                    std::cout << grey << "SCH" << static_cast<int>(schnIdx)
                              << ": " << static_cast<int>(value) << def;
                }
                break;
            }
            }

            /* Odmah propagiraj promenu u lokalnu kontrolnu strukturu modula */
            FX_setControlValue(kbHits, value);
        }

        kbHits++;
        if (kbHits >= (2 + FX_MAX_OUTPUT_CHANNELS))
            kbHits = 0;
    }
}