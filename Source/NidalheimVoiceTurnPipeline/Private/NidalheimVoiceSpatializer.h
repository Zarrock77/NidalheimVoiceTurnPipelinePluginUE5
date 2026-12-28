#pragma once

#include "CoreMinimal.h"
#include <atomic>

/** One way the voice reaches the listener's head: straight, or bounced off the ground or a wall. */
struct FNidalheimVoicePath
{
    /** Level at the head, 0..1. 0: this path is not heard. */
    float Gain = 0.f;
    /** How much later than the direct sound it arrives, seconds. */
    float Delay = 0.f;
    /**
     * Where it arrives from, seen from the head: X ahead, Y to the right, Z up. Its length, 0 to 1, is how much
     * of a direction it has: none for a voice nothing places, or one right on top of the listener.
     */
    FVector3f Arrival = FVector3f::ZeroVector;
    /** Low-pass along the way (air, snow, wood, obstacle), Hz. */
    float CutoffHz = 20000.f;
    /** What is left of the highs of a voice that leaves the mouth away from where it faces, 0..1. */
    float Highs = 1.f;
};

/** Everything that shapes the voice at one moment: where it comes from and what the place does to it. */
struct FNidalheimVoiceScene
{
    static constexpr int32 MaxReflections = 6;

    FNidalheimVoicePath Direct;
    FNidalheimVoicePath Reflections[MaxReflections];
    /** Low end left of a close-miked voice at this distance: dB below 250 Hz, 0 or less. */
    float BodyDb = 0.f;
    /** Reverberation of an enclosed place the voice is spoken in: level 0..1 and decay to -60 dB, seconds. */
    float RoomLevel = 0.f;
    float RoomSeconds = 0.4f;

    /** A voice nothing places: centered, at the level it was recorded at. */
    static FNidalheimVoiceScene Unplaced();
};

/**
 * Renders the (mono) NPC voice as the player would hear it from where it is spoken.
 *
 * Each path (direct sound, ground, walls) reaches each ear through the filter a real head and outer ear give a
 * sound from that direction (measured on a KEMAR dummy head, see NidalheimVoiceHeadTable.inl), and reaches the
 * ear turned away up to 0.65 ms later: that is what places a voice outside the head on headphones, ahead,
 * behind, above or below. A speaker turned away sounds duller. The place adds its reflections with their real
 * delays and directions: almost nothing over snow in the open, a clear bounce next to the rampart, a room
 * inside a house.
 *
 * Deliberately not routed through the engine AudioMixer, whose latency is what the miniaudio playback path
 * exists to avoid. The game thread publishes scenes; the audio thread eases towards them, so a 30 Hz update
 * never clicks.
 */
class FNidalheimVoiceSpatializer
{
public:
    /** The rate of the voice, and of the ear filters. */
    static constexpr int32 SampleRate = 24000;
    static constexpr int32 EarTaps = 32;
    /** Samples by which everything is late: room to place a sound between two samples. */
    static constexpr int32 Latency = 8;
    static constexpr float OpenCutoffHz = 20000.f;
    /** cm/s. */
    static constexpr float SpeedOfSound = 34300.f;
    /** cm. */
    static constexpr float HeadRadius = 8.75f;
    /** Longest extra travel a reflection may have, seconds: past it the ear would hear a separate echo, which rough log walls and snow do not give. */
    static constexpr float MaxReflectionDelay = 0.05f;

    struct FListener
    {
        FVector Location = FVector::ZeroVector;
        FVector Forward = FVector::ForwardVector;
        FVector Right = FVector::RightVector;
        FVector Up = FVector::UpVector;
    };

    struct FSource
    {
        FVector Location = FVector::ZeroVector;
        /** Where the mouth is turned. Zero when unknown: the voice then leaves alike in every direction. */
        FVector Facing = FVector::ZeroVector;
    };

    /**
     * Distances in Unreal units (cm): the voice keeps its recorded level up to Reference and is silent past Max.
     * Soft ground and the open air take more than distance alone: past GroundFrom, GroundDbPerMeter more per metre.
     * Distance takes the highs (the snow far more than the air): 30 m away, what lies above AirHighsAt30m (Hz) is going.
     */
    struct FRange
    {
        float Reference = 150.f;
        float Max = 6000.f;
        float GroundFrom = 1000.f;
        float GroundDbPerMeter = 0.4f;
        float AirHighsAt30m = 2500.f;
    };

    /** What an obstacle takes from the straight path: dB off the body of the voice (500 Hz), and dB more off its highs (4 kHz). */
    struct FShadow
    {
        float Db = 0.f;
        float HighsDb = 0.f;
    };

    /** Level of a voice after Distance cm of travel: 6 dB less per doubling, what the ground takes, and a fade-out over the last tenth of the range. */
    static float LevelAt(float Distance, const FRange& Range);
    /** -3 dB point of what the air leaves of a voice after Distance cm. */
    static float AirCutoff(float Distance, const FRange& Range);
    /** What is left of the chest of a close-miked voice after Distance cm, dB below 250 Hz. */
    static float BodyAt(float Distance);
    /** Time by which a sound from the side (sine of the lateral angle) reaches the far ear late, seconds. */
    static float InterauralDelay(float Side);
    /**
     * What a mouth turned to Facing sends towards Departure, next to what it sends straight ahead: the whole
     * voice (OutLevel) and, on top of that, its highs (OutHighs), both 0..1.
     */
    static void MouthTowards(const FVector& Facing, const FVector& Departure, float& OutLevel, float& OutHighs);
    /** The filter an ear gives a sound arriving from Arrival (see FNidalheimVoicePath): EarTaps coefficients. */
    static void EarFilter(const FVector3f& Arrival, bool bRightEar, float OutTaps[EarTaps]);

    /**
     * The shadow of an obstacle the voice gets round, each way round being Detours[i] cm longer than the straight
     * line (over the top, by a side): the longer the detour the deeper the shadow, the highs go first, and several
     * ways round add up.
     */
    static FShadow ShadowBehind(TConstArrayView<float> Detours);
    /** The shadow of an obstacle with no way round within reach: what gets through it. */
    static FShadow ShadowThrough();
    /** The same for a thin wooden partition (a door, a gate of planks): much more gets through. */
    static FShadow ShadowThin();

    /** The straight path from Source, less what an obstacle takes from it. */
    static FNidalheimVoicePath DirectPath(const FSource& Source, const FListener& Listener, const FRange& Range, const FShadow& Shadow);

    /**
     * Where a sound from Source bounces on the flat surface through PlanePoint to reach Listener, and how far it
     * travels in all. False when the surface cannot send it there (one of them is behind it).
     */
    static bool ReflectionPoint(const FVector& Source, const FVector& Listener, const FVector& PlanePoint, const FVector& PlaneNormal,
        FVector& OutPoint, float& OutLength);

    /** The path of a reflection that bounces at Point after Length cm of travel, off a surface that returns Reflectivity of it below SurfaceCutoffHz. */
    static FNidalheimVoicePath ReflectedPath(const FSource& Source, const FVector& Point, float Length, const FListener& Listener, const FRange& Range,
        float Reflectivity, float SurfaceCutoffHz);

    /** Game thread. Scene for the speech tagged Tag (0: whatever plays). Two speeches are kept: the one playing and the next. */
    void SetScene(uint32 Tag, const FNidalheimVoiceScene& Scene);

    /** Audio thread only. Writes Frames interleaved stereo frames from Frames mono frames of the speech tagged Tag. */
    void MixToStereo(const int16* Mono, int16* Stereo, uint32 Frames, uint32 Tag = 0);

private:
    static constexpr int32 PathCount = 1 + FNidalheimVoiceScene::MaxReflections;
    static constexpr int32 RingSize = 16384;

    /** Four delay lines feeding one another: what a room keeps of a voice after it. */
    struct FTail
    {
        static constexpr int32 Lines = 4;
        static constexpr int32 Size = 2048;

        float Buffers[Lines][Size] = {};
        float Damp[Lines] = {};
        int32 Index = 0;
        int32 Left = 0;

        void Feed(float Send, const int32 Delays[Lines], const float Feedback[Lines], float DampCoef, float Out[2]);
        void Settle();
    };

    struct FEar
    {
        float Delay = 0.f;
        float Gain = 0.f;
        float Low = 1.f;
        float Highs = 1.f;
        float Taps[EarTaps] = {};
    };

    struct FPathState
    {
        FNidalheimVoicePath Now;
        FEar Ears[2];
        float Heard[2][EarTaps] = {};
        float MouthIn[2] = { 0.f, 0.f };
        float MouthLow[2] = { 0.f, 0.f };
        float LowOut[2] = { 0.f, 0.f };
    };

    struct FSlot
    {
        uint32 Tag = 0;
        FNidalheimVoiceScene Scene;
    };

    void ReadScene(uint32 Tag, FNidalheimVoiceScene& Out);
    static void EarsFor(const FNidalheimVoicePath& Path, FEar OutEars[2]);
    float ReadRing(float DelaySamples) const;

    // Written by the game thread, copied by the audio thread (sequence lock: the reader retries a torn copy).
    FSlot Slots[2];
    std::atomic<uint32> Sequence{0};
    int32 NextSlot = 0;

    // Owned by the audio thread.
    FNidalheimVoiceScene Target = FNidalheimVoiceScene::Unplaced();
    FPathState Paths[PathCount];
    float Ring[RingSize] = {};
    int32 WriteIndex = 0;
    int32 HeardIndex = 0;
    float Body = 1.f;
    float BodyLow = 0.f;
    float RoomLevel = 0.f;
    float RoomSeconds = 0.4f;
    FTail Room;
    uint32 LastTag = 0;
    bool bSnapped = false;
};
