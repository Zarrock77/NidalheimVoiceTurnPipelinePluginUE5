#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "NidalheimVoiceDevices.h"
#include "NidalheimVoiceTurnPipelineComponent.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNidalheimVoiceDevicesTest, "NidalheimVoiceTurnPipeline.Devices",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNidalheimVoiceDevicesTest::RunTest(const FString& Parameters)
{
    using FComponent = UNidalheimVoiceTurnPipelineComponent;

    // A build machine may have no sound card: the lists are then empty, and the rest has nothing to open.
    const FNidalheimVoiceDevices Devices = NidalheimVoiceDevices::List();
    AddInfo(FString::Printf(TEXT("%d microphones, %d outputs"), Devices.Capture.Num(), Devices.Playback.Num()));
    for (const TArray<FNidalheimVoiceDevice>* List : { &Devices.Capture, &Devices.Playback })
    {
        TSet<FString> Ids;
        for (const FNidalheimVoiceDevice& Device : *List)
        {
            TestFalse(TEXT("A device has a name"), Device.Name.IsEmpty());
            TestFalse(TEXT("A device has an id"), Device.Id.IsEmpty());
            TestFalse(TEXT("An id is listed once"), Ids.Contains(Device.Id));
            Ids.Add(Device.Id);
        }
    }
    if (Devices.Playback.IsEmpty()) return true;

    const FString Before = FComponent::GetPlaybackDevice();
    FComponent* Component = NewObject<FComponent>(GetTransientPackage());

    FComponent::SetPlaybackDevice(Devices.Playback.Last().Id);
    Component->EnsureMiniAudioPlaybackStarted();
    TestNotNull(TEXT("The chosen output opens"), Component->MiniAudioPlaybackDevice);

    AddExpectedError(TEXT("falling back to the Windows default"), EAutomationExpectedErrorFlags::Contains, 1);
    FComponent::SetPlaybackDevice(TEXT("{unplugged}"));
    TestNotNull(TEXT("An unplugged output falls back to the default one, at once"), Component->MiniAudioPlaybackDevice);

    Component->TearDownMiniAudioPlayback();
    FComponent::SetPlaybackDevice(Before);
    return true;
}

#endif
