#include "NidalheimVoiceSpatializer.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace NidalheimVoiceSpatializerTests
{
    using FSpat = FNidalheimVoiceSpatializer;
    constexpr float Rate = static_cast<float>(FSpat::SampleRate);
    const FVector3f Ahead(1.f, 0.f, 0.f);
    const FVector3f OnTheRight(0.f, 1.f, 0.f);
    const FVector3f OnTheLeft(0.f, -1.f, 0.f);
    const FVector3f Behind(-1.f, 0.f, 0.f);
    const FVector3f Above(0.5f, 0.f, 0.8660254f);

    /** Renders Mono through Spatializer in blocks of 120 frames, like the device. */
    void Render(FSpat& Spatializer, const TArray<int16>& Mono, TArray<int16>& Stereo, uint32 Tag = 0)
    {
        Stereo.SetNumZeroed(Mono.Num() * 2);
        for (int32 Done = 0; Done < Mono.Num(); Done += 120)
        {
            const int32 Count = FMath::Min(120, Mono.Num() - Done);
            Spatializer.MixToStereo(Mono.GetData() + Done, Stereo.GetData() + Done * 2, Count, Tag);
        }
    }

    TArray<int16> Impulse(int32 Frames, int16 Height = 10000)
    {
        TArray<int16> Mono;
        Mono.SetNumZeroed(Frames);
        Mono[0] = Height;
        return Mono;
    }

    TArray<int16> Tone(int32 Frames, float Hertz, float Height = 8000.f)
    {
        TArray<int16> Mono;
        Mono.SetNumUninitialized(Frames);
        for (int32 Index = 0; Index < Frames; ++Index)
        {
            Mono[Index] = static_cast<int16>(Height * FMath::Sin(2.f * PI * Hertz * static_cast<float>(Index) / Rate));
        }
        return Mono;
    }

    /** Loudness of one ear over the frames [From, To). */
    float Level(const TArray<int16>& Stereo, int32 Ear, int32 From, int32 To)
    {
        double Sum = 0.;
        for (int32 Index = From; Index < To; ++Index)
        {
            const double Sample = Stereo[2 * Index + Ear];
            Sum += Sample * Sample;
        }
        return static_cast<float>(FMath::Sqrt(Sum / FMath::Max(To - From, 1)));
    }

    /** First frame at which an ear gets at least half of the loudest it gets. */
    int32 Onset(const TArray<int16>& Stereo, int32 Ear)
    {
        int32 Peak = 0;
        for (int32 Index = 0; Index < Stereo.Num() / 2; ++Index)
        {
            Peak = FMath::Max(Peak, FMath::Abs(static_cast<int32>(Stereo[2 * Index + Ear])));
        }
        for (int32 Index = 0; Peak > 0 && Index < Stereo.Num() / 2; ++Index)
        {
            if (2 * FMath::Abs(static_cast<int32>(Stereo[2 * Index + Ear])) >= Peak) return Index;
        }
        return INDEX_NONE;
    }

    FNidalheimVoiceScene From(const FVector3f& Arrival, float Gain = 1.f)
    {
        FNidalheimVoiceScene Scene = FNidalheimVoiceScene::Unplaced();
        Scene.Direct.Gain = Gain;
        Scene.Direct.Arrival = Arrival;
        return Scene;
    }

    /** Loudness of both ears for a steady tone arriving from Arrival. */
    void Hear(const FVector3f& Arrival, float Hertz, float& OutLeft, float& OutRight)
    {
        const TUniquePtr<FSpat> Head = MakeUnique<FSpat>();
        Head->SetScene(0, From(Arrival));
        TArray<int16> Stereo;
        Render(*Head, Tone(2400, Hertz), Stereo);
        OutLeft = Level(Stereo, 0, 1200, 2400);
        OutRight = Level(Stereo, 1, 1200, 2400);
    }

    float Energy(const float* Taps)
    {
        float Sum = 0.f;
        for (int32 Tap = 0; Tap < FSpat::EarTaps; ++Tap) Sum += Taps[Tap] * Taps[Tap];
        return Sum;
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNidalheimVoiceSpatializerTest,
    "NidalheimVoiceTurnPipeline.Playback.Spatializer.Place",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNidalheimVoiceSpatializerTest::RunTest(const FString& Parameters)
{
    using namespace NidalheimVoiceSpatializerTests;
    const FSpat::FRange Range{ 200.f, 6000.f, 1000.f, 0.f, 8165.f };
    const FSpat::FRange OverSnow{ 200.f, 6000.f, 1000.f, 0.4f, 8165.f };
    const FSpat::FListener Listener{ FVector::ZeroVector, FVector::ForwardVector, FVector::RightVector };
    const auto At = [&](const FVector& Source, const FSpat::FShadow& Shadow = FSpat::FShadow(), const FVector& Facing = FVector::ZeroVector)
    {
        return FSpat::DirectPath({ Source, Facing }, Listener, Range, Shadow);
    };

    // Level: what was recorded up close, 6 dB less per doubling, still there far away.
    TestEqual(TEXT("Inside the reference distance: recorded level"), FSpat::LevelAt(150.f, Range), 1.f);
    TestEqual(TEXT("Twice the reference distance: 6 dB less"), FSpat::LevelAt(400.f, Range), 0.5f, 1e-4f);
    TestEqual(TEXT("At 40 m villagers talking are still heard, 26 dB down"), FSpat::LevelAt(4000.f, Range), 0.05f, 1e-4f);
    TestTrue(TEXT("Near the limit the voice fades out below the spreading law"), FSpat::LevelAt(5700.f, Range) < 200.f / 5700.f);
    TestEqual(TEXT("At the limit: silent"), FSpat::LevelAt(6000.f, Range), 0.f);
    TestEqual(TEXT("Over snow, close by: nothing more is lost"), FSpat::LevelAt(800.f, OverSnow), FSpat::LevelAt(800.f, Range));
    TestEqual(TEXT("Over snow at 30 m: 8 dB under the open field"), FSpat::LevelAt(3000.f, OverSnow), FSpat::LevelAt(3000.f, Range) * 0.3981f, 1e-4f);
    TestTrue(TEXT("Walking from 19 m to 34 m over snow: more than 10 dB quieter"), FSpat::LevelAt(3400.f, OverSnow) < FSpat::LevelAt(1900.f, OverSnow) * 0.316f);
    TestEqual(TEXT("Past the limit: silent"), FSpat::LevelAt(9000.f, Range), 0.f);

    // Timbre with the distance.
    TestEqual(TEXT("Close by: the air takes nothing"), FSpat::AirCutoff(200.f, Range), FSpat::OpenCutoffHz);
    TestEqual(TEXT("At 40 m the highs go past about 7 kHz"), FSpat::AirCutoff(4000.f, Range), 7071.f, 1.f);
    TestTrue(TEXT("The farther, the duller"), FSpat::AirCutoff(2000.f, Range) > FSpat::AirCutoff(5000.f, Range));

    TestEqual(TEXT("Face to face: the chest of the voice is whole"), FSpat::BodyAt(120.f), 0.f);
    TestEqual(TEXT("Across the yard: the chest is gone"), FSpat::BodyAt(2000.f), -8.f, 1e-3f);
    TestTrue(TEXT("In between: partly"), FSpat::BodyAt(500.f) < -1.f && FSpat::BodyAt(500.f) > -7.f);

    // The head: the ear turned away gets the sound late.
    TestEqual(TEXT("Straight ahead: both ears at once"), FSpat::InterauralDelay(0.f), 0.f);
    TestEqual(TEXT("From the side: 0.66 ms late at the far ear"), FSpat::InterauralDelay(1.f), 0.000656f, 0.000005f);
    TestEqual(TEXT("Left or right alike"), FSpat::InterauralDelay(-0.5f), FSpat::InterauralDelay(0.5f));

    // The ears: measured filters, one per direction.
    float Left[FSpat::EarTaps];
    float Right[FSpat::EarTaps];
    FSpat::EarFilter(FVector3f::ZeroVector, false, Left);
    TestTrue(TEXT("No direction: the voice as recorded"), Left[0] == 1.f && Energy(Left) == 1.f);
    FSpat::EarFilter(Ahead, false, Left);
    FSpat::EarFilter(Ahead, true, Right);
    TestTrue(TEXT("Straight ahead: the same at both ears"), FMemory::Memcmp(Left, Right, sizeof(Left)) == 0 && Energy(Left) > 0.3f);
    float Sum = 0.f;
    for (const float Tap : Left) Sum += Tap;
    TestEqual(TEXT("The head leaves the lows alone"), Sum, 1.f, 0.1f);
    FSpat::EarFilter(OnTheRight, false, Left);
    FSpat::EarFilter(OnTheRight, true, Right);
    TestTrue(TEXT("From the right: the right ear gets far more than the left"), Energy(Right) > 4.f * Energy(Left));
    float Mirror[FSpat::EarTaps];
    FSpat::EarFilter(OnTheLeft, false, Mirror);
    TestTrue(TEXT("From the left: the mirror image"), FMemory::Memcmp(Mirror, Right, sizeof(Right)) == 0);
    float Half[FSpat::EarTaps];
    FSpat::EarFilter(OnTheRight * 0.5f, true, Half);
    TestTrue(TEXT("Half a direction: halfway to the voice as recorded"),
        FMath::IsNearlyEqual(Half[0], 0.5f + 0.5f * Right[0], 1e-4f) && FMath::IsNearlyEqual(Half[5], 0.5f * Right[5], 1e-4f));
    float High[FSpat::EarTaps];
    FSpat::EarFilter(Above, true, High);
    FSpat::EarFilter(Ahead, true, Right);
    TestTrue(TEXT("From above: not the filter of a sound ahead"), FMemory::Memcmp(High, Right, sizeof(Right)) != 0);
    float Under[FSpat::EarTaps];
    FSpat::EarFilter(FVector3f(0.f, 0.f, -1.f), true, Under);
    TestTrue(TEXT("Straight below the measurements: the lowest one, no NaN"), FMath::IsFinite(Energy(Under)) && Energy(Under) > 0.1f);

    // The mouth: a speaker turned away is quieter, and duller still.
    float Whole = 0.f;
    float Highs = 0.f;
    FSpat::MouthTowards(FVector::ZeroVector, FVector(1, 0, 0), Whole, Highs);
    TestTrue(TEXT("A voice with no facing leaves alike everywhere"), Whole == 1.f && Highs == 1.f);
    FSpat::MouthTowards(FVector(1, 0, 0), FVector(300, 0, 0), Whole, Highs);
    TestTrue(TEXT("Spoken at you: all of it"), FMath::IsNearlyEqual(Whole, 1.f, 1e-4f) && FMath::IsNearlyEqual(Highs, 1.f, 1e-4f));
    FSpat::MouthTowards(FVector(1, 0, 0), FVector(0, 300, 0), Whole, Highs);
    TestTrue(TEXT("Spoken across you: 1.6 dB down, the highs 4 dB more"), FMath::IsNearlyEqual(Whole, 0.833f, 0.005f) && FMath::IsNearlyEqual(Highs, 0.614f, 0.005f));
    FSpat::MouthTowards(FVector(1, 0, 0), FVector(-300, 0, 0), Whole, Highs);
    TestTrue(TEXT("Spoken away from you: 4.5 dB down, the highs 12 dB more"), FMath::IsNearlyEqual(Whole, 0.596f, 0.005f) && FMath::IsNearlyEqual(Highs, 0.251f, 0.005f));

    // Where the voice comes from.
    TestTrue(TEXT("Straight ahead"), At(FVector(600, 0, 0)).Arrival.Equals(Ahead, 1e-4f));
    TestTrue(TEXT("On the right"), At(FVector(0, 600, 0)).Arrival.Equals(OnTheRight, 1e-4f));
    TestTrue(TEXT("On the left"), At(FVector(0, -600, 0)).Arrival.Equals(OnTheLeft, 1e-4f));
    TestTrue(TEXT("Behind"), At(FVector(-600, 0, 0)).Arrival.Equals(Behind, 1e-4f));
    TestTrue(TEXT("Up on the rampart walk"), At(FVector(300, 0, 300)).Arrival.Equals(FVector3f(0.7071f, 0.f, 0.7071f), 1e-3f));
    TestTrue(TEXT("Right against the head the direction eases in"), At(FVector(0, 30, 0)).Arrival.Equals(OnTheRight * 0.5f, 1e-4f));
    const FNidalheimVoicePath OnTop = At(FVector::ZeroVector);
    TestTrue(TEXT("On top of the listener: no direction, unfiltered, no NaN"),
        OnTop.Gain == 1.f && OnTop.Arrival.IsZero() && OnTop.CutoffHz == FSpat::OpenCutoffHz && OnTop.Highs == 1.f);
    const FSpat::FListener LookingUp{ FVector::ZeroVector, FVector(0, 0, 1), FVector::RightVector, FVector(-1, 0, 0) };
    TestTrue(TEXT("Head tilted back: what was ahead is now below"),
        FSpat::DirectPath({ FVector(600, 0, 0) }, LookingUp, Range, FSpat::FShadow()).Arrival.Equals(FVector3f(0.f, 0.f, -1.f), 1e-4f));

    // Something in the way: the voice gets round it, the worse the longer the way round.
    const FSpat::FShadow Grazing = FSpat::ShadowBehind({ 0.f });
    const FSpat::FShadow Merlon = FSpat::ShadowBehind({ 5.f });
    const FSpat::FShadow Rampart = FSpat::ShadowBehind({ 180.f });
    TestTrue(TEXT("Nothing to get round: no shadow"), FSpat::ShadowBehind({}).Db == 0.f && FSpat::ShadowBehind({}).HighsDb == 0.f);
    TestTrue(TEXT("Just out of sight: 5 dB down, highs and all"), FMath::IsNearlyEqual(Grazing.Db, 4.77f, 0.02f) && Grazing.HighsDb < 0.01f);
    TestTrue(TEXT("A hand's detour: 8 dB down, 6 dB more off the highs"), FMath::IsNearlyEqual(Merlon.Db, 7.7f, 0.1f) && FMath::IsNearlyEqual(Merlon.HighsDb, 6.5f, 0.2f));
    TestTrue(TEXT("Over the rampart: as deep as a shadow gets outdoors"), Rampart.Db == 12.f && Rampart.HighsDb == 9.f);
    const FSpat::FShadow Post = FSpat::ShadowBehind({ 2.f, 2.f });
    TestTrue(TEXT("Round both sides of a post: half the shadow of a wall's edge"), Post.Db < FSpat::ShadowBehind({ 2.f }).Db - 2.9f && Post.Db > 2.f);
    const FSpat::FShadow Thin = FSpat::ShadowThin();
    TestTrue(TEXT("Through a gate of planks: far more than through a wall"), Thin.Db < FSpat::ShadowThrough().Db - 5.f && Thin.HighsDb < FSpat::ShadowThrough().HighsDb - 5.f);
    const FSpat::FShadow Through = FSpat::ShadowThrough();
    TestTrue(TEXT("No way round: through the wall, deeper and duller than any way round"), Through.Db > Rampart.Db && Through.HighsDb > Rampart.HighsDb);

    const FNidalheimVoicePath Clear = At(FVector(1000, 0, 0));
    const FNidalheimVoicePath Walled = At(FVector(1000, 0, 0), Through);
    const FNidalheimVoicePath Partly = At(FVector(1000, 0, 0), Merlon);
    TestEqual(TEXT("Through a wall: 14 dB quieter"), Walled.Gain, Clear.Gain * 0.1995f, 1e-3f);
    TestEqual(TEXT("Through a wall: muffled"), Walled.CutoffHz, 814.5f, 2.f);
    TestTrue(TEXT("Behind a merlon: in between, the highs past 2 kHz going"), Partly.Gain < Clear.Gain && Partly.Gain > Walled.Gain
        && Partly.CutoffHz > 1900.f && Partly.CutoffHz < 2400.f);

    // Which way the speaker is turned.
    const FNidalheimVoicePath Facing = At(FVector(1000, 0, 0), FSpat::FShadow(), FVector(-1, 0, 0));
    const FNidalheimVoicePath TurnedAway = At(FVector(1000, 0, 0), FSpat::FShadow(), FVector(1, 0, 0));
    TestTrue(TEXT("A speaker facing the listener: as if he had no facing"), FMath::IsNearlyEqual(Facing.Gain, Clear.Gain, 1e-4f) && FMath::IsNearlyEqual(Facing.Highs, 1.f, 1e-4f));
    TestTrue(TEXT("A speaker turned away: quieter and duller"), FMath::IsNearlyEqual(TurnedAway.Gain, Clear.Gain * 0.596f, 0.002f) && FMath::IsNearlyEqual(TurnedAway.Highs, 0.251f, 0.005f));
    const FNidalheimVoicePath TurnedAwayWalled = At(FVector(1000, 0, 0), Through, FVector(1, 0, 0));
    TestTrue(TEXT("Through a wall his facing no longer counts"), FMath::IsNearlyEqual(TurnedAwayWalled.Gain, Walled.Gain, 1e-4f) && FMath::IsNearlyEqual(TurnedAwayWalled.Highs, 1.f, 1e-5f));

    // A wall sends the voice back: speaker at the origin, listener 4 m to his right, wall 5 m ahead of both.
    FVector Bounce;
    float Length = 0.f;
    const FVector Speaker(0, 0, 0);
    const FVector Hearer(0, 400, 0);
    TestTrue(TEXT("A wall both face sends the voice back"), FSpat::ReflectionPoint(Speaker, Hearer, FVector(500, 0, 0), FVector(-1, 0, 0), Bounce, Length));
    TestTrue(TEXT("It bounces halfway between them on the wall"), Bounce.Equals(FVector(500, 200, 0), 0.01));
    TestEqual(TEXT("And travels the mirrored way"), Length, FMath::Sqrt(1000.f * 1000.f + 400.f * 400.f), 0.01f);
    TestFalse(TEXT("A wall seen from behind sends nothing back"), FSpat::ReflectionPoint(Speaker, Hearer, FVector(500, 0, 0), FVector(1, 0, 0), Bounce, Length));
    TestFalse(TEXT("Nor a wall the listener is behind"), FSpat::ReflectionPoint(Speaker, FVector(800, 400, 0), FVector(500, 0, 0), FVector(-1, 0, 0), Bounce, Length));

    const FSpat::FListener AtHearer{ Hearer, FVector::ForwardVector, FVector::RightVector };
    const float Direct = 400.f;
    const float Mirrored = FMath::Sqrt(1000.f * 1000.f + 400.f * 400.f);
    const FNidalheimVoicePath Echo = FSpat::ReflectedPath({ Speaker }, FVector(500, 200, 0), Mirrored, AtHearer, Range, 0.65f, 6000.f);
    TestEqual(TEXT("The echo comes as late as its detour"), Echo.Delay, (Mirrored - Direct) / FSpat::SpeedOfSound, 1e-6f);
    TestEqual(TEXT("At the level of its journey, less what the wall keeps"), Echo.Gain, FSpat::LevelAt(Mirrored, Range) * 0.65f, 1e-5f);
    TestTrue(TEXT("From where it bounced: ahead and to the left"), Echo.Arrival.Y < -0.3f && Echo.Arrival.X > 0.8f);
    TestEqual(TEXT("Without the highs the wall keeps"), Echo.CutoffHz, 6000.f);
    TestEqual(TEXT("A detour too long to matter is not heard"),
        FSpat::ReflectedPath({ Speaker }, FVector(20000, 0, 0), 40000.f, AtHearer, Range, 0.65f, 6000.f).Gain, 0.f);
    // The speaker talks at the wall: the listener beside him gets a dull voice and a bright echo.
    const FSpat::FSource AtTheWall{ Speaker, FVector(1, 0, 0) };
    const FNidalheimVoicePath Beside = FSpat::DirectPath(AtTheWall, AtHearer, Range, FSpat::FShadow());
    const FNidalheimVoicePath OffTheWall = FSpat::ReflectedPath(AtTheWall, FVector(500, 200, 0), Mirrored, AtHearer, Range, 0.65f, 6000.f);
    TestTrue(TEXT("A speaker talking at a wall: the echo keeps the highs the direct voice lost"), OffTheWall.Highs > 0.9f && Beside.Highs < 0.65f);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNidalheimVoiceSpatializerEarsTest,
    "NidalheimVoiceTurnPipeline.Playback.Spatializer.Ears",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNidalheimVoiceSpatializerEarsTest::RunTest(const FString& Parameters)
{
    using namespace NidalheimVoiceSpatializerTests;
    TArray<int16> Stereo;

    {
        // Nothing places the voice: it comes out as recorded.
        const TUniquePtr<FSpat> Plain = MakeUnique<FSpat>();
        TArray<int16> Steady;
        Steady.Init(1000, 240);
        Render(*Plain, Steady, Stereo);
        TestTrue(TEXT("Unplaced: the recorded level on both ears"), Stereo[2 * 239] == 1000 && Stereo[2 * 239 + 1] == 1000);
        Render(*Plain, Impulse(240), Stereo);
        TestTrue(TEXT("Unplaced: untouched, a third of a millisecond late"),
            Stereo[2 * FSpat::Latency] > 9900 && Stereo[2 * FSpat::Latency + 1] > 9900 && Level(Stereo, 0, FSpat::Latency + 2, 240) < 2.f);
    }
    {
        // The ear turned away gets the sound later: that delay is half of what puts a voice outside the head.
        const TUniquePtr<FSpat> Right = MakeUnique<FSpat>();
        Right->SetScene(0, From(OnTheRight));
        Render(*Right, Impulse(240), Stereo);
        TestEqual(TEXT("Voice on the right: the right ear gets it at once"), Onset(Stereo, 1), FSpat::Latency);
        const int32 Late = Onset(Stereo, 0) - Onset(Stereo, 1);
        TestTrue(TEXT("Voice on the right: the left ear gets it 0.66 ms later"), Late >= 14 && Late <= 17);
        // The other half: the filter a real ear gives a sound from that side.
        float Taps[FSpat::EarTaps];
        FSpat::EarFilter(OnTheRight, true, Taps);
        bool bMeasured = true;
        for (int32 Tap = 0; Tap < 12; ++Tap)
        {
            bMeasured &= FMath::Abs(static_cast<float>(Stereo[2 * (FSpat::Latency + Tap) + 1]) - 10000.f * Taps[Tap]) < 150.f;
        }
        TestTrue(TEXT("Voice on the right: the right ear gets it through its measured filter"), bMeasured);

        const TUniquePtr<FSpat> Left = MakeUnique<FSpat>();
        Left->SetScene(0, From(OnTheLeft));
        Render(*Left, Impulse(240), Stereo);
        TestTrue(TEXT("Voice on the left: the other way round"), Onset(Stereo, 0) == FSpat::Latency && Onset(Stereo, 1) - Onset(Stereo, 0) >= 14);

        const TUniquePtr<FSpat> Front = MakeUnique<FSpat>();
        Front->SetScene(0, From(Ahead));
        Render(*Front, Impulse(240), Stereo);
        bool bSame = true;
        for (int32 Index = 0; Index < 240; ++Index) bSame &= Stereo[2 * Index] == Stereo[2 * Index + 1];
        TestTrue(TEXT("Voice ahead: both ears at once, and alike"), Onset(Stereo, 0) == FSpat::Latency && bSame);
    }
    {
        // The head hides the highs from the far ear and leaves the lows.
        float Near = 0.f;
        float Far = 0.f;
        Hear(OnTheRight, 6000.f, Far, Near);
        TestTrue(TEXT("Highs from the right: more than 10 dB down at the left ear"), Far < Near * 0.3f);
        Hear(OnTheRight, 150.f, Far, Near);
        TestTrue(TEXT("Lows from the right: nearly as loud at the left ear"), Far > Near * 0.75f);

        // The outer ear tells ahead from behind and from above.
        float Facing = 0.f;
        float Back = 0.f;
        float Other = 0.f;
        Hear(Ahead, 4000.f, Facing, Other);
        Hear(Behind, 4000.f, Back, Other);
        TestTrue(TEXT("From behind: duller than from ahead, on both ears alike"), Back < Facing * 0.85f && FMath::IsNearlyEqual(Back, Other, 1.f));
        float Overhead = 0.f;
        Hear(Ahead, 8000.f, Facing, Other);
        Hear(Above, 8000.f, Overhead, Other);
        TestTrue(TEXT("From above: the gap the outer ear leaves near 8 kHz for a sound ahead is filled"), Overhead > Facing * 2.f);
    }
    {
        // A speaker turned away: the highs of his voice are down, the rest is there.
        FNidalheimVoiceScene Scene = From(Ahead);
        Scene.Direct.Highs = 0.251f;
        const TUniquePtr<FSpat> Dull = MakeUnique<FSpat>();
        Dull->SetScene(0, Scene);
        Render(*Dull, Tone(2400, 6000.f), Stereo);
        const float HighsAway = Level(Stereo, 0, 1200, 2400);
        Render(*Dull, Tone(2400, 200.f), Stereo);
        const float LowsAway = Level(Stereo, 0, 1200, 2400);
        float HighsFacing = 0.f;
        float LowsFacing = 0.f;
        float Other = 0.f;
        Hear(Ahead, 6000.f, HighsFacing, Other);
        Hear(Ahead, 200.f, LowsFacing, Other);
        TestTrue(TEXT("Turned away: highs about 11 dB down"), HighsAway < HighsFacing * 0.33f && HighsAway > HighsFacing * 0.22f);
        TestTrue(TEXT("Turned away: lows untouched"), LowsAway > LowsFacing * 0.95f);
    }
    {
        // A wall: the same voice again, later, fainter, from its own side.
        FNidalheimVoiceScene Scene = From(Ahead);
        Scene.Reflections[1].Gain = 0.5f;
        Scene.Reflections[1].Delay = 0.01f;
        Scene.Reflections[1].Arrival = OnTheLeft;
        const TUniquePtr<FSpat> Walled = MakeUnique<FSpat>();
        Walled->SetScene(0, Scene);
        Render(*Walled, Impulse(480), Stereo);
        const int32 Echo = 240 + FSpat::Latency;
        TestTrue(TEXT("Nothing between the voice and its echo"), Level(Stereo, 0, 48, Echo - 8) < 5.f && Level(Stereo, 1, 48, Echo - 8) < 5.f);
        TestTrue(TEXT("The echo of a wall on the left reaches the left ear 10 ms later"), FMath::Abs(static_cast<int32>(Stereo[2 * Echo])) > 2000);
        TestTrue(TEXT("And the right ear after it, duller"), FMath::Abs(static_cast<int32>(Stereo[2 * Echo + 1])) < 200 && Level(Stereo, 1, Echo + 10, Echo + 40) > 20.f);
    }
    {
        // Muffling, silence, too loud.
        FNidalheimVoiceScene Dull = FNidalheimVoiceScene::Unplaced();
        Dull.Direct.CutoffHz = 300.f;
        TArray<int16> Sharp;
        Sharp.SetNumUninitialized(480);
        for (int32 Index = 0; Index < Sharp.Num(); ++Index) Sharp[Index] = Index % 2 == 0 ? 1000 : -1000;
        const TUniquePtr<FSpat> Open = MakeUnique<FSpat>();
        Render(*Open, Sharp, Stereo);
        TestTrue(TEXT("Highs go through an open voice"), Level(Stereo, 0, 240, 480) > 900.f);
        const TUniquePtr<FSpat> Muffled = MakeUnique<FSpat>();
        Muffled->SetScene(0, Dull);
        Render(*Muffled, Sharp, Stereo);
        TestTrue(TEXT("Highs are stripped from a muffled voice"), Level(Stereo, 0, 240, 480) < 100.f);

        const TUniquePtr<FSpat> Silent = MakeUnique<FSpat>();
        Silent->SetScene(0, From(Ahead, 0.f));
        TArray<int16> Steady;
        Steady.Init(1000, 240);
        Render(*Silent, Steady, Stereo);
        TestTrue(TEXT("Out of range: silence"), Level(Stereo, 0, 0, 240) == 0.f && Level(Stereo, 1, 0, 240) == 0.f);

        const TUniquePtr<FSpat> Loud = MakeUnique<FSpat>();
        Loud->SetScene(0, From(FVector3f::ZeroVector, 1.5f));
        Steady.Init(30000, 240);
        Render(*Loud, Steady, Stereo);
        TestTrue(TEXT("Too loud for the ear: rounded off under full scale, never wrapped round"), Stereo[2 * 239] > 30000 && Stereo[2 * 239] <= 32767);
        Steady.Init(-30000, 240);
        Render(*Loud, Steady, Stereo);
        TestTrue(TEXT("Too loud the other way: the same"), Stereo[2 * 239] < -30000 && Stereo[2 * 239] >= -32767);
    }
    {
        // Moving: the level glides. A new speech: it starts where its speaker stands.
        const TUniquePtr<FSpat> Moving = MakeUnique<FSpat>();
        TArray<int16> Steady;
        Steady.Init(1000, 120);
        Moving->SetScene(7, From(FVector3f::ZeroVector, 0.f));
        Render(*Moving, Steady, Stereo, 7);
        Moving->SetScene(7, From(FVector3f::ZeroVector));
        Render(*Moving, Steady, Stereo, 7);
        TestTrue(TEXT("Same speech, voice coming closer: the level rises smoothly"), Stereo[0] < 100 && Stereo[2 * 119] > Stereo[2 * 10] && Stereo[2 * 119] < 1000);

        Moving->SetScene(8, From(OnTheLeft));
        Render(*Moving, Impulse(120), Stereo, 8);
        TestTrue(TEXT("Next speech, from the left: placed from its first sample"), Onset(Stereo, 0) == FSpat::Latency && Onset(Stereo, 1) - Onset(Stereo, 0) >= 14);
        Moving->SetScene(7, From(OnTheRight));
        Render(*Moving, Impulse(120), Stereo, 8);
        TestTrue(TEXT("Each speech keeps its own place"), Onset(Stereo, 0) == FSpat::Latency && Onset(Stereo, 1) - Onset(Stereo, 0) >= 14);
    }
    {
        // The listener turns his head while the voice lasts: no click, the voice passes from one ear to the other.
        const TUniquePtr<FSpat> Turning = MakeUnique<FSpat>();
        Turning->SetScene(0, From(OnTheLeft));
        const TArray<int16> Voice = Tone(4800, 500.f);
        TArray<int16> Whole;
        Whole.SetNumZeroed(Voice.Num() * 2);
        for (int32 Done = 0; Done < Voice.Num(); Done += 120)
        {
            const float Turn = PI * FMath::Clamp(static_cast<float>(Done - 1200) / 2400.f, 0.f, 1.f);
            Turning->SetScene(0, From(FVector3f(FMath::Sin(Turn), -FMath::Cos(Turn), 0.f)));
            Turning->MixToStereo(Voice.GetData() + Done, Whole.GetData() + Done * 2, 120, 0);
        }
        int32 Jump = 0;
        for (int32 Index = 1; Index < Voice.Num(); ++Index)
        {
            Jump = FMath::Max(Jump, FMath::Abs(static_cast<int32>(Whole[2 * Index]) - static_cast<int32>(Whole[2 * (Index - 1)])));
        }
        // A 500 Hz tone at this level moves by 1400 from one sample to the next at most.
        TestTrue(TEXT("Turning the head: no click"), Jump < 2500);
        TestTrue(TEXT("Turning the head: the voice went from the left ear to the right"),
            Level(Whole, 0, 600, 1200) > Level(Whole, 1, 600, 1200) && Level(Whole, 1, 4200, 4800) > Level(Whole, 0, 4200, 4800));
    }
    {
        // Under a roof the place rings on; outdoors nothing does.
        FNidalheimVoiceScene Indoors = From(Ahead);
        Indoors.RoomLevel = 0.5f;
        Indoors.RoomSeconds = 0.5f;
        const TUniquePtr<FSpat> Room = MakeUnique<FSpat>();
        Room->SetScene(0, Indoors);
        Render(*Room, Impulse(4800), Stereo);
        TestTrue(TEXT("Indoors the voice rings on after it"), Level(Stereo, 0, 1200, 2400) > 5.f && Level(Stereo, 1, 1200, 2400) > 5.f);
        TestTrue(TEXT("And dies away"), Level(Stereo, 0, 3600, 4800) < Level(Stereo, 0, 1200, 2400) * 0.5f);
        const TUniquePtr<FSpat> Outdoors = MakeUnique<FSpat>();
        Outdoors->SetScene(0, From(Ahead));
        Render(*Outdoors, Impulse(4800), Stereo);
        TestTrue(TEXT("Outdoors nothing rings"), Level(Stereo, 0, 240, 4800) < 1.f);
    }
    return true;
}

#endif
