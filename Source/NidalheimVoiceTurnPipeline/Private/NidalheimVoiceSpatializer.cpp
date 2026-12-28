#include "NidalheimVoiceSpatializer.h"

namespace
{
#include "NidalheimVoiceHeadTable.inl"

    static_assert(HeadRate == FNidalheimVoiceSpatializer::SampleRate);
    static_assert(HeadTaps == FNidalheimVoiceSpatializer::EarTaps);
    static_assert((HeadTaps & (HeadTaps - 1)) == 0);

    constexpr float Rate = static_cast<float>(FNidalheimVoiceSpatializer::SampleRate);
    // The open field: 6 dB less at every doubling of the distance.
    constexpr float SpreadExponent = 1.f;
    constexpr float FadeFraction = 0.1f;
    // Air takes the highs in proportion to the frequency squared and to the distance.
    constexpr float AirReferenceMeters = 30.f;
    // Round an obstacle (Maekawa): the loss in dB is 10 log(3 + 20 N), N being the detour counted in half
    // wavelengths. Outdoors a barrier never takes more than some 12 dB off a voice (the wind, the ground and what
    // stands around carry it past), nor more than 9 dB more off its highs. With no way round, the voice comes
    // through the wall: 14 dB down, and little left above 800 Hz.
    constexpr float ShadowBodyHz = 500.f;
    constexpr float ShadowHighsHz = 4000.f;
    constexpr float ShadowDeepDb = 12.f;
    constexpr float ShadowDeepHighsDb = 9.f;
    constexpr float ShadowThroughDb = 14.f;
    constexpr float ShadowThroughHighsDb = 14.f;
    // Planks with gaps between them: 8 dB down, and the highs slip through the gaps.
    constexpr float ShadowThinDb = 8.f;
    constexpr float ShadowThinHighsDb = 5.f;
    // A voice recorded a hand away from the mouth has a chest that nobody hears from across a yard.
    constexpr float BodyNearCm = 150.f;
    constexpr float BodyFarCm = 1200.f;
    constexpr float BodyFarDb = -8.f;
    constexpr float BodyCornerHz = 250.f;
    // Right on top of the listener a direction means nothing: it eases in over this distance.
    constexpr float NearZoneCm = 60.f;
    // A talker heard from behind (Chu and Warnock, 2002): the whole voice some 4.5 dB down, and what lies above
    // 1 kHz another 12 dB. From his side: 1.6 dB and 4 dB.
    constexpr float MouthBehindDb = -4.5f;
    constexpr float MouthBehindHighsDb = -12.f;
    constexpr float MouthCornerHz = 1000.f;
    constexpr float SmoothSeconds = 0.03f;
    constexpr float SilentGain = 1.0e-4f;
    constexpr float RoomDampHz = 3500.f;
    constexpr int32 RoomDelays[4] = { 601, 743, 907, 1103 };
    // Several paths adding up at the ear turned to the voice can pass full scale: the top is rounded off, not cut.
    constexpr float LimitKnee = 24000.f;
    constexpr float LimitTop = 32767.f;

    constexpr int32 DelayTaps = 2 * FNidalheimVoiceSpatializer::Latency;
    constexpr int32 DelayPhases = 64;
    constexpr double DelayWindow = 4.;

    /** Windowed sinc kernels that read the voice between two samples without dulling it (flat to 10 kHz). */
    struct FDelayKernels
    {
        float Taps[DelayPhases + 1][DelayTaps];

        FDelayKernels()
        {
            const auto Bessel = [](double X)
            {
                double Sum = 1.;
                double Term = 1.;
                for (int32 Order = 1; Order < 24; ++Order)
                {
                    Term *= (X / (2. * Order)) * (X / (2. * Order));
                    Sum += Term;
                }
                return Sum;
            };
            const int32 Half = DelayTaps / 2;
            for (int32 Phase = 0; Phase <= DelayPhases; ++Phase)
            {
                const double Part = static_cast<double>(Phase) / DelayPhases;
                double Kernel[DelayTaps];
                double Sum = 0.;
                for (int32 Tap = 0; Tap < DelayTaps; ++Tap)
                {
                    const double X = static_cast<double>(Tap - (Half - 1)) - Part;
                    const double Sinc = FMath::Abs(X) < 1.e-9 ? 1. : FMath::Sin(UE_DOUBLE_PI * X) / (UE_DOUBLE_PI * X);
                    const double Inside = FMath::Max(1. - (X / Half) * (X / Half), 0.);
                    Kernel[Tap] = Sinc * Bessel(DelayWindow * FMath::Sqrt(Inside)) / Bessel(DelayWindow);
                    Sum += Kernel[Tap];
                }
                for (int32 Tap = 0; Tap < DelayTaps; ++Tap)
                {
                    Taps[Phase][Tap] = static_cast<float>(Kernel[Tap] / Sum);
                }
            }
        }
    };
    const FDelayKernels GDelayKernels;

    float LerpLog(float From, float To, float Alpha)
    {
        return FMath::Exp(FMath::Lerp(FMath::Loge(From), FMath::Loge(To), Alpha));
    }

    float OnePoleCoefficient(float CutoffHz)
    {
        return 1.f - FMath::Exp(-2.f * PI * CutoffHz / Rate);
    }

    float FromDb(float Db)
    {
        return FMath::Pow(10.f, Db / 20.f);
    }

    int16 ToSample(float Value)
    {
        const float Size = FMath::Abs(Value);
        const float Kept = Size <= LimitKnee ? Size : LimitKnee + (LimitTop - LimitKnee) * FMath::Tanh((Size - LimitKnee) / (LimitTop - LimitKnee));
        return static_cast<int16>(FMath::RoundToInt(Value < 0.f ? -Kept : Kept));
    }

    void Settle(float& State)
    {
        if (FMath::Abs(State) < 1.0e-15f) State = 0.f;
    }

    /** A world direction as the head sees it: X ahead, Y to the right, Z up. */
    FVector3f Seen(const FVector& Direction, const FNidalheimVoiceSpatializer::FListener& Listener)
    {
        return FVector3f(
            static_cast<float>(FVector::DotProduct(Direction, Listener.Forward.GetSafeNormal())),
            static_cast<float>(FVector::DotProduct(Direction, Listener.Right.GetSafeNormal())),
            static_cast<float>(FVector::DotProduct(Direction, Listener.Up.GetSafeNormal())));
    }

    const int16* HeadAt(int32 Row, int32 Column)
    {
        const int32 Wrapped = ((Column % HeadAzimuths) + HeadAzimuths) % HeadAzimuths;
        return HeadTable + (Row * HeadAzimuths + Wrapped) * HeadTaps;
    }
}

FNidalheimVoiceScene FNidalheimVoiceScene::Unplaced()
{
    FNidalheimVoiceScene Scene;
    Scene.Direct.Gain = 1.f;
    return Scene;
}

float FNidalheimVoiceSpatializer::LevelAt(float Distance, const FRange& Range)
{
    const float Reference = FMath::Max(Range.Reference, 1.f);
    const float Max = FMath::Max(Range.Max, Reference + 1.f);
    if (Distance >= Max) return 0.f;
    const float FadeStart = Max * (1.f - FadeFraction);
    const float Fade = Distance > FadeStart ? (Max - Distance) / (Max - FadeStart) : 1.f;
    const float Ground = FromDb(-FMath::Max(Range.GroundDbPerMeter, 0.f) * FMath::Max(Distance - Range.GroundFrom, 0.f) / 100.f);
    return FMath::Pow(Reference / FMath::Max(Distance, Reference), SpreadExponent) * Ground * Fade;
}

float FNidalheimVoiceSpatializer::AirCutoff(float Distance, const FRange& Range)
{
    const float Meters = Distance / 100.f;
    const float Highs = FMath::Max(Range.AirHighsAt30m, 100.f);
    return Meters > KINDA_SMALL_NUMBER ? FMath::Min(OpenCutoffHz, Highs * FMath::Sqrt(AirReferenceMeters / Meters)) : OpenCutoffHz;
}

float FNidalheimVoiceSpatializer::BodyAt(float Distance)
{
    const float Span = FMath::Log2(BodyFarCm / BodyNearCm);
    return BodyFarDb * FMath::Clamp(FMath::Log2(FMath::Max(Distance, BodyNearCm) / BodyNearCm) / Span, 0.f, 1.f);
}

float FNidalheimVoiceSpatializer::InterauralDelay(float Side)
{
    const float Lateral = FMath::Asin(FMath::Clamp(FMath::Abs(Side), 0.f, 1.f));
    return HeadRadius / SpeedOfSound * (Lateral + FMath::Sin(Lateral));
}

void FNidalheimVoiceSpatializer::MouthTowards(const FVector& Facing, const FVector& Departure, float& OutLevel, float& OutHighs)
{
    OutLevel = 1.f;
    OutHighs = 1.f;
    const FVector Ahead = Facing.GetSafeNormal();
    const FVector Way = Departure.GetSafeNormal();
    if (Ahead.IsNearlyZero() || Way.IsNearlyZero()) return;
    // 0 straight ahead of the mouth, 0.5 beside it, 1 behind the head.
    const float Away = FMath::Pow(FMath::Clamp(0.5f * (1.f - static_cast<float>(FVector::DotProduct(Ahead, Way))), 0.f, 1.f), 1.5f);
    OutLevel = FromDb(MouthBehindDb * Away);
    OutHighs = FromDb(MouthBehindHighsDb * Away);
}

void FNidalheimVoiceSpatializer::EarFilter(const FVector3f& Arrival, bool bRightEar, float OutTaps[EarTaps])
{
    const float Size = Arrival.Size();
    const float Weight = FMath::Min(Size, 1.f);
    FMemory::Memzero(OutTaps, sizeof(float) * EarTaps);
    // What has no direction is left as recorded.
    OutTaps[0] = 1.f - Weight;
    if (Weight <= KINDA_SMALL_NUMBER)
    {
        OutTaps[0] = 1.f;
        return;
    }

    const FVector3f From = Arrival / Size;
    const float Azimuth = FMath::RadiansToDegrees(FMath::Atan2(From.Y, From.X));
    const float Elevation = FMath::RadiansToDegrees(FMath::Asin(FMath::Clamp(From.Z, -1.f, 1.f)));
    // The table holds one ear, by the angle of the sound towards that ear: the other ear is its mirror.
    const float Column = ((bRightEar ? Azimuth : -Azimuth) + 180.f) / HeadAzimuthStep;
    const float Row = FMath::Clamp((Elevation - HeadFirstElevation) / HeadElevationStep, 0.f, static_cast<float>(HeadElevations - 1));
    const int32 Column0 = FMath::FloorToInt(Column);
    const int32 Row0 = FMath::Min(FMath::FloorToInt(Row), HeadElevations - 1);
    const int32 Row1 = FMath::Min(Row0 + 1, HeadElevations - 1);
    const float ColumnPart = Column - static_cast<float>(Column0);
    const float RowPart = Row - static_cast<float>(Row0);
    const int16* Corners[4] = { HeadAt(Row0, Column0), HeadAt(Row0, Column0 + 1), HeadAt(Row1, Column0), HeadAt(Row1, Column0 + 1) };
    const float Shares[4] = { (1.f - RowPart) * (1.f - ColumnPart), (1.f - RowPart) * ColumnPart, RowPart * (1.f - ColumnPart), RowPart * ColumnPart };
    for (int32 Tap = 0; Tap < EarTaps; ++Tap)
    {
        float Sum = 0.f;
        for (int32 Corner = 0; Corner < 4; ++Corner)
        {
            Sum += Shares[Corner] * static_cast<float>(Corners[Corner][Tap]);
        }
        OutTaps[Tap] += Weight * HeadScale * Sum;
    }
}

FNidalheimVoiceSpatializer::FShadow FNidalheimVoiceSpatializer::ShadowBehind(TConstArrayView<float> Detours)
{
    float Body = 0.f;
    float Highs = 0.f;
    for (const float Detour : Detours)
    {
        const float HalfWaves = 2.f * FMath::Max(Detour, 0.f) / SpeedOfSound;
        Body += 1.f / (3.f + 20.f * HalfWaves * ShadowBodyHz);
        Highs += 1.f / (3.f + 20.f * HalfWaves * ShadowHighsHz);
    }
    FShadow Out;
    if (Body <= 0.f) return Out;
    Out.Db = FMath::Clamp(-10.f * FMath::LogX(10.f, Body), 0.f, ShadowDeepDb);
    Out.HighsDb = FMath::Clamp(-10.f * FMath::LogX(10.f, Highs) - Out.Db, 0.f, ShadowDeepHighsDb);
    return Out;
}

FNidalheimVoiceSpatializer::FShadow FNidalheimVoiceSpatializer::ShadowThrough()
{
    return FShadow{ ShadowThroughDb, ShadowThroughHighsDb };
}

FNidalheimVoiceSpatializer::FShadow FNidalheimVoiceSpatializer::ShadowThin()
{
    return FShadow{ ShadowThinDb, ShadowThinHighsDb };
}

FNidalheimVoicePath FNidalheimVoiceSpatializer::DirectPath(const FSource& Source, const FListener& Listener, const FRange& Range, const FShadow& Shadow)
{
    FNidalheimVoicePath Out;
    const FVector ToSource = Source.Location - Listener.Location;
    const float Distance = static_cast<float>(ToSource.Size());
    float Level = 1.f;
    float Highs = 1.f;
    MouthTowards(Source.Facing, -ToSource, Level, Highs);
    // The deeper the shadow, the less it counts which way the mouth is turned: the voice comes round or through.
    const float Hidden = FMath::Clamp(Shadow.Db / ShadowThroughDb, 0.f, 1.f);
    Out.Gain = LevelAt(Distance, Range) * FromDb(-FMath::Max(Shadow.Db, 0.f)) * FMath::Lerp(Level, 1.f, Hidden);
    Out.Highs = FMath::Lerp(Highs, 1.f, Hidden);
    // The low-pass that takes HighsDb off 4 kHz.
    const float Behind = Shadow.HighsDb > 0.05f ? ShadowHighsHz / FMath::Sqrt(FMath::Pow(10.f, Shadow.HighsDb / 10.f) - 1.f) : OpenCutoffHz;
    Out.CutoffHz = FMath::Min(AirCutoff(Distance, Range), Behind);
    if (Distance < KINDA_SMALL_NUMBER) return Out;

    Out.Arrival = Seen(ToSource / Distance, Listener) * FMath::Min(Distance / NearZoneCm, 1.f);
    return Out;
}

bool FNidalheimVoiceSpatializer::ReflectionPoint(const FVector& Source, const FVector& Listener, const FVector& PlanePoint, const FVector& PlaneNormal,
    FVector& OutPoint, float& OutLength)
{
    const FVector Normal = PlaneNormal.GetSafeNormal();
    const double SourceHeight = FVector::DotProduct(Source - PlanePoint, Normal);
    const double ListenerHeight = FVector::DotProduct(Listener - PlanePoint, Normal);
    if (Normal.IsNearlyZero() || SourceHeight <= 1. || ListenerHeight <= 1.) return false;

    const FVector Image = Source - Normal * (2. * SourceHeight);
    OutPoint = Image + (Listener - Image) * (SourceHeight / (SourceHeight + ListenerHeight));
    OutLength = static_cast<float>(FVector::Dist(Image, Listener));
    return true;
}

FNidalheimVoicePath FNidalheimVoiceSpatializer::ReflectedPath(const FSource& Source, const FVector& Point, float Length, const FListener& Listener,
    const FRange& Range, float Reflectivity, float SurfaceCutoffHz)
{
    FNidalheimVoicePath Out;
    const float Delay = (Length - static_cast<float>(FVector::Dist(Source.Location, Listener.Location))) / SpeedOfSound;
    const FVector ToPoint = Point - Listener.Location;
    const float Reach = static_cast<float>(ToPoint.Size());
    if (Delay < 0.f || Delay > MaxReflectionDelay || Reach < KINDA_SMALL_NUMBER) return Out;

    float Level = 1.f;
    MouthTowards(Source.Facing, Point - Source.Location, Level, Out.Highs);
    Out.Gain = LevelAt(Length, Range) * FMath::Clamp(Reflectivity, 0.f, 1.f) * Level;
    Out.Delay = Delay;
    Out.CutoffHz = FMath::Min(AirCutoff(Length, Range), SurfaceCutoffHz);
    Out.Arrival = Seen(ToPoint / Reach, Listener);
    return Out;
}

void FNidalheimVoiceSpatializer::SetScene(uint32 Tag, const FNidalheimVoiceScene& Scene)
{
    const int32 Index = Slots[0].Tag == Tag ? 0 : Slots[1].Tag == Tag ? 1 : NextSlot;
    Sequence.fetch_add(1);
    Slots[Index].Tag = Tag;
    Slots[Index].Scene = Scene;
    NextSlot = 1 - Index;
    Sequence.fetch_add(1);
}

void FNidalheimVoiceSpatializer::ReadScene(uint32 Tag, FNidalheimVoiceScene& Out)
{
    for (int32 Attempt = 0; Attempt < 4; ++Attempt)
    {
        const uint32 Before = Sequence.load();
        if (Before & 1u) continue;
        const FSlot First = Slots[0];
        const FSlot Second = Slots[1];
        const int32 Latest = 1 - NextSlot;
        if (Sequence.load() != Before) continue;
        if (Before == 0) return;
        if (First.Tag == Tag) Out = First.Scene;
        else if (Second.Tag == Tag) Out = Second.Scene;
        else if (Tag == 0) Out = Latest == 0 ? First.Scene : Second.Scene;
        return;
    }
}

void FNidalheimVoiceSpatializer::EarsFor(const FNidalheimVoicePath& Path, FEar OutEars[2])
{
    const float Side = FMath::Clamp(Path.Arrival.Y, -1.f, 1.f);
    const float Late = InterauralDelay(Side) * Rate;
    const float Base = FMath::Max(Path.Delay, 0.f) * Rate + static_cast<float>(Latency);
    const float Low = OnePoleCoefficient(FMath::Clamp(Path.CutoffHz, 20.f, OpenCutoffHz));
    for (int32 Ear = 0; Ear < 2; ++Ear)
    {
        const bool bRight = Ear == 1;
        FEar& Out = OutEars[Ear];
        Out.Delay = Base + ((bRight ? Side < 0.f : Side > 0.f) ? Late : 0.f);
        Out.Gain = Path.Gain;
        Out.Low = Low;
        Out.Highs = FMath::Clamp(Path.Highs, 0.f, 1.f);
        EarFilter(Path.Arrival, bRight, Out.Taps);
    }
}

float FNidalheimVoiceSpatializer::ReadRing(float DelaySamples) const
{
    const float Delay = FMath::Clamp(DelaySamples, static_cast<float>(Latency), static_cast<float>(RingSize - DelayTaps - 1));
    const int32 Whole = static_cast<int32>(Delay);
    const float Position = (Delay - static_cast<float>(Whole)) * DelayPhases;
    const int32 Phase = FMath::Min(static_cast<int32>(Position), DelayPhases - 1);
    const float Blend = Position - static_cast<float>(Phase);
    const float* Before = GDelayKernels.Taps[Phase];
    const float* After = GDelayKernels.Taps[Phase + 1];
    const int32 Newest = WriteIndex - Whole + Latency - 1;
    float Sum = 0.f;
    for (int32 Tap = 0; Tap < DelayTaps; ++Tap)
    {
        Sum += (Before[Tap] + (After[Tap] - Before[Tap]) * Blend) * Ring[(Newest - Tap) & (RingSize - 1)];
    }
    return Sum;
}

void FNidalheimVoiceSpatializer::FTail::Feed(float Send, const int32 Delays[Lines], const float Feedback[Lines], float DampCoef, float Out[2])
{
    float Heard[Lines];
    float Sum = 0.f;
    for (int32 Line = 0; Line < Lines; ++Line)
    {
        const float Read = Buffers[Line][(Index - Delays[Line]) & (Size - 1)];
        Damp[Line] += DampCoef * (Read - Damp[Line]);
        Heard[Line] = Damp[Line];
        Sum += Heard[Line];
    }
    for (int32 Line = 0; Line < Lines; ++Line)
    {
        Buffers[Line][Index] = Send + Feedback[Line] * (Heard[Line] - 0.5f * Sum);
    }
    Index = (Index + 1) & (Size - 1);
    // Each ear gets its own lines: what comes back from all around is never the same at both ears.
    Out[0] += 0.5f * (Heard[0] + Heard[2]);
    Out[1] += 0.5f * (Heard[1] + Heard[3]);
}

void FNidalheimVoiceSpatializer::FTail::Settle()
{
    for (float& State : Damp)
    {
        if (FMath::Abs(State) < 1.0e-15f) State = 0.f;
    }
}

void FNidalheimVoiceSpatializer::MixToStereo(const int16* Mono, int16* Stereo, uint32 Frames, uint32 Tag)
{
    if (Frames == 0) return;

    // Between two speeches nothing is tagged: the last one keeps its place while its echoes die away.
    const bool bNewSpeech = Tag != 0 && Tag != LastTag;
    if (Tag != 0) LastTag = Tag;
    ReadScene(LastTag, Target);
    // A new speech starts where its speaker stands instead of sliding there from the previous one,
    // and what is left of the previous one must not come back as an echo of it.
    const bool bSnap = !bSnapped || bNewSpeech;
    if (bSnapped && bNewSpeech) FMemory::Memzero(Ring, sizeof(Ring));
    bSnapped = true;
    const float Ease = bSnap ? 1.f : 1.f - FMath::Exp(-static_cast<float>(Frames) / (Rate * SmoothSeconds));

    FEar From[PathCount][2];
    FEar To[PathCount][2];
    bool bLive[PathCount];
    bool bTurning[PathCount];
    for (int32 Index = 0; Index < PathCount; ++Index)
    {
        const FNidalheimVoicePath& Goal = Index == 0 ? Target.Direct : Target.Reflections[Index - 1];
        FPathState& State = Paths[Index];
        if (bSnap || State.Now.Gain < SilentGain)
        {
            // Nothing is heard of it: it takes its new place at once, then fades in. Sliding a delay would bend the pitch.
            const float Gain = bSnap ? Goal.Gain : State.Now.Gain;
            State.Now = Goal;
            State.Now.Gain = Gain;
            EarsFor(State.Now, State.Ears);
            FMemory::Memzero(State.Heard, sizeof(State.Heard));
            for (int32 Ear = 0; Ear < 2; ++Ear)
            {
                State.MouthIn[Ear] = State.MouthLow[Ear] = State.LowOut[Ear] = 0.f;
            }
        }
        From[Index][0] = State.Ears[0];
        From[Index][1] = State.Ears[1];
        const FVector3f Before = State.Now.Arrival;
        const FVector3f Turned = FMath::Lerp(Before, Goal.Arrival, Ease);
        State.Now.Arrival = Turned.GetSafeNormal() * FMath::Lerp(Before.Size(), Goal.Arrival.Size(), Ease);
        State.Now.Gain += (Goal.Gain - State.Now.Gain) * Ease;
        State.Now.Delay += (Goal.Delay - State.Now.Delay) * Ease;
        State.Now.Highs += (Goal.Highs - State.Now.Highs) * Ease;
        State.Now.CutoffHz = LerpLog(FMath::Clamp(State.Now.CutoffHz, 20.f, OpenCutoffHz), FMath::Clamp(Goal.CutoffHz, 20.f, OpenCutoffHz), Ease);
        if (Goal.Gain < SilentGain && State.Now.Gain < SilentGain) State.Now.Gain = 0.f;
        EarsFor(State.Now, State.Ears);
        To[Index][0] = State.Ears[0];
        To[Index][1] = State.Ears[1];
        bLive[Index] = From[Index][0].Gain > 0.f || To[Index][0].Gain > 0.f;
        bTurning[Index] = !Before.Equals(State.Now.Arrival, 1.0e-4f);
    }

    const float BodyGoal = FromDb(FMath::Clamp(Target.BodyDb, -24.f, 0.f));
    const float BodyFrom = bSnap ? BodyGoal : Body;
    Body = BodyFrom + (BodyGoal - BodyFrom) * Ease;
    const float BodyCoef = OnePoleCoefficient(BodyCornerHz);
    // What lies under the corner of the mouth, by a low-pass that lets nothing through at the top of the band.
    const float MouthWarp = FMath::Tan(PI * MouthCornerHz / Rate);
    const float MouthFeed = MouthWarp / (1.f + MouthWarp);
    const float MouthBack = (1.f - MouthWarp) / (1.f + MouthWarp);

    const float RoomFrom = bSnap ? Target.RoomLevel : RoomLevel;
    RoomLevel = RoomFrom + (FMath::Clamp(Target.RoomLevel, 0.f, 1.f) - RoomFrom) * Ease;
    RoomSeconds = FMath::Clamp(Target.RoomSeconds, 0.1f, 2.f);
    // The room keeps ringing after the voice has left it.
    if (RoomFrom > SilentGain || RoomLevel > SilentGain) Room.Left = static_cast<int32>(Rate * RoomSeconds * 1.5f);
    const bool bRoom = Room.Left > 0;
    Room.Left = FMath::Max(Room.Left - static_cast<int32>(Frames), 0);
    float RoomFeedback[FTail::Lines];
    for (int32 Line = 0; Line < FTail::Lines; ++Line)
    {
        RoomFeedback[Line] = FMath::Pow(10.f, -3.f * static_cast<float>(RoomDelays[Line]) / (Rate * RoomSeconds));
    }
    const float RoomDampCoef = OnePoleCoefficient(RoomDampHz);

    const float Step = 1.f / static_cast<float>(Frames);
    for (uint32 Frame = 0; Frame < Frames; ++Frame)
    {
        const float Alpha = static_cast<float>(Frame + 1) * Step;
        const float Sample = static_cast<float>(Mono[Frame]);
        BodyLow += BodyCoef * (Sample - BodyLow);
        WriteIndex = (WriteIndex + 1) & (RingSize - 1);
        Ring[WriteIndex] = Sample + (FMath::Lerp(BodyFrom, Body, Alpha) - 1.f) * BodyLow;
        HeardIndex = (HeardIndex + 1) & (EarTaps - 1);

        float Out[2] = { 0.f, 0.f };
        float DirectHeard = 0.f;
        for (int32 Index = 0; Index < PathCount; ++Index)
        {
            if (!bLive[Index]) continue;
            FPathState& State = Paths[Index];
            for (int32 Ear = 0; Ear < 2; ++Ear)
            {
                const FEar& A = From[Index][Ear];
                const FEar& B = To[Index][Ear];
                float* Heard = State.Heard[Ear];
                Heard[HeardIndex] = ReadRing(FMath::Lerp(A.Delay, B.Delay, Alpha));
                float Filtered = 0.f;
                for (int32 Tap = 0; Tap < EarTaps; ++Tap)
                {
                    Filtered += B.Taps[Tap] * Heard[(HeardIndex - Tap) & (EarTaps - 1)];
                }
                if (bTurning[Index])
                {
                    // The head or the speaker moved: the filter of the old direction hands over to the new one.
                    float Old = 0.f;
                    for (int32 Tap = 0; Tap < EarTaps; ++Tap)
                    {
                        Old += A.Taps[Tap] * Heard[(HeardIndex - Tap) & (EarTaps - 1)];
                    }
                    Filtered = FMath::Lerp(Old, Filtered, Alpha);
                }
                State.MouthLow[Ear] = MouthFeed * (Filtered + State.MouthIn[Ear]) + MouthBack * State.MouthLow[Ear];
                State.MouthIn[Ear] = Filtered;
                const float Spoken = State.MouthLow[Ear] + FMath::Lerp(A.Highs, B.Highs, Alpha) * (Filtered - State.MouthLow[Ear]);
                State.LowOut[Ear] += FMath::Lerp(A.Low, B.Low, Alpha) * (Spoken - State.LowOut[Ear]);
                const float Arrived = State.LowOut[Ear] * FMath::Lerp(A.Gain, B.Gain, Alpha);
                Out[Ear] += Arrived;
                if (Index == 0) DirectHeard += 0.5f * Arrived;
            }
        }

        if (bRoom)
        {
            // The room rings with what gets out of it: a voice heard through a wall leaves a muffled ring.
            Room.Feed(DirectHeard * FMath::Lerp(RoomFrom, RoomLevel, Alpha), RoomDelays, RoomFeedback, RoomDampCoef, Out);
        }

        Stereo[2 * Frame] = ToSample(Out[0]);
        Stereo[2 * Frame + 1] = ToSample(Out[1]);
    }

    Settle(BodyLow);
    for (FPathState& State : Paths)
    {
        for (int32 Ear = 0; Ear < 2; ++Ear)
        {
            Settle(State.MouthLow[Ear]);
            Settle(State.LowOut[Ear]);
        }
    }
    Room.Settle();
}
