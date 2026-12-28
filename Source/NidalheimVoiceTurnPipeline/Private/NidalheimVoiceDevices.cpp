#include "NidalheimVoiceDevices.h"
#include "Async/Async.h"

#include "miniaudio.h"

namespace
{
    TArray<FNidalheimVoiceDevice> ToDevices(const ma_device_info* Infos, const ma_uint32 Count)
    {
        TArray<FNidalheimVoiceDevice> Devices;
        for (ma_uint32 Index = 0; Index < Count; ++Index)
        {
            FNidalheimVoiceDevice& Device = Devices.AddDefaulted_GetRef();
            for (const auto Char : Infos[Index].id.wasapi)
            {
                if (Char == 0) break;
                Device.Id.AppendChar(static_cast<TCHAR>(Char));
            }
            Device.Name = UTF8_TO_TCHAR(Infos[Index].name);
        }
        return Devices;
    }
}

FNidalheimVoiceDevices NidalheimVoiceDevices::List()
{
    FNidalheimVoiceDevices Devices;
    const TUniquePtr<ma_context> Context = MakeUnique<ma_context>();
    if (ma_context_init(nullptr, 0, nullptr, Context.Get()) != MA_SUCCESS) return Devices;

    ma_device_info* Playback = nullptr;
    ma_device_info* Capture = nullptr;
    ma_uint32 PlaybackCount = 0;
    ma_uint32 CaptureCount = 0;
    if (ma_context_get_devices(Context.Get(), &Playback, &PlaybackCount, &Capture, &CaptureCount) == MA_SUCCESS)
    {
        Devices.Playback = ToDevices(Playback, PlaybackCount);
        Devices.Capture = ToDevices(Capture, CaptureCount);
    }
    ma_context_uninit(Context.Get());
    return Devices;
}

void NidalheimVoiceDevices::ListAsync(TFunction<void(const FNidalheimVoiceDevices&)> OnListed)
{
    AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [OnListed = MoveTemp(OnListed)]() mutable
    {
        AsyncTask(ENamedThreads::GameThread, [OnListed = MoveTemp(OnListed), Devices = List()]() { OnListed(Devices); });
    });
}
