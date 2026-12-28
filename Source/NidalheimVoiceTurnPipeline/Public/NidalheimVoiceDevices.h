#pragma once

#include "CoreMinimal.h"

/** A microphone or an output, as Windows knows it. The id is the WASAPI endpoint id, which the engine mixer uses too. */
struct FNidalheimVoiceDevice
{
    FString Id;
    FString Name;
};

struct FNidalheimVoiceDevices
{
    TArray<FNidalheimVoiceDevice> Capture;
    TArray<FNidalheimVoiceDevice> Playback;
};

namespace NidalheimVoiceDevices
{
    /** What is plugged in right now. Asks the audio service, so it can take a while: not for the game thread. */
    NIDALHEIMVOICETURNPIPELINE_API FNidalheimVoiceDevices List();

    /** Same, from a background thread; OnListed is called on the game thread. */
    NIDALHEIMVOICETURNPIPELINE_API void ListAsync(TFunction<void(const FNidalheimVoiceDevices&)> OnListed);
}
