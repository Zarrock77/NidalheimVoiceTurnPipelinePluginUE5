#include "NidalheimVoiceTurnPipelineComponent.h"
#include "NidalheimSpeechPlaybackBuffer.h"
#include "NidalheimVoiceSpatializer.h"
#include "GameFramework/Actor.h"
#include "GameFramework/PlayerController.h"
#include "IWebSocket.h"
#include "WebSocketsModule.h"
#include "Modules/ModuleManager.h"
#include "Engine/World.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/HitResult.h"
#include "Engine/OverlapResult.h"
#include "GameFramework/Pawn.h"
#include "TimerManager.h"
#include "GenericPlatform/GenericPlatformHttp.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "Misc/Base64.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "SocketSubsystem.h"
#include "AddressInfoTypes.h"
#include "UObject/UObjectIterator.h"

#include "miniaudio.h"

DEFINE_LOG_CATEGORY_STATIC(LogNidalheimVoiceTurn, Log, All);

namespace
{
    // Capture is mono PCM16; the rate is UNidalheimVoiceTurnPipelineComponent::CaptureSampleRate and is
    // declared to the backend in `audio_config`. miniaudio converts from the device's native rate
    // (e.g. 16 kHz on Bluetooth HFP, 44.1 kHz on cheap mics), so we always emit at that rate.
    constexpr ma_uint32 kCaptureChannels = 1;

    // Playback format. The backend's TTS emits 24 kHz mono PCM16 by default and announces it in
    // `audio_start`; receiving at the source rate avoids server-side resampling. miniaudio handles
    // any conversion to the playback device's native rate.
    constexpr ma_uint32 kPlaybackSampleRate = 24000;
    constexpr ma_uint32 kPlaybackChannels = 1;
    // The device itself is stereo so the voice can be balanced; the TTS stream stays mono.
    constexpr ma_uint32 kOutputChannels = 2;
    // How often the speaker/listener positions are republished to the audio thread.
    constexpr float kSpatialUpdateSeconds = 1.f / 30.f;
    // An obstacle shadows the voice over a quarter of a second, so passing a tree does not flicker.
    constexpr float kShadowDbPerSecond = 56.f;
    // The surfaces around the speaker and the listener are looked for ten times a second; what they send back
    // follows both of them at every update in between.
    constexpr double kSurfaceRefreshSeconds = 0.1;
    constexpr float kSurfaceReach = 2500.f;
    constexpr int32 kLevelRays = 12;
    constexpr int32 kRaisedRays = 6;
    constexpr float kRaisedDegrees = 35.f;
    constexpr float kGroundReach = 400.f;
    // The ground is looked for under the line of sight, where the voice would bounce: a few tries settle on its real
    // height there, within a hand, and the spot is checked a hand above it.
    constexpr int32 kGroundLooks = 3;
    constexpr float kGroundSlack = 150.f;
    constexpr float kGroundTolerance = 15.f;
    constexpr float kGroundClearance = 10.f;
    constexpr float kGroundNormalZ = 0.7f;
    constexpr float kRoofReach = 700.f;
    constexpr float kRoomReach = 800.f;
    // Fresh snow drinks a voice: little comes back from the ground, and none of its highs. A floor under a roof is wood.
    constexpr float kSnowReflectivity = 0.3f;
    constexpr float kSnowCutoffHz = 1500.f;
    constexpr float kFloorReflectivity = 0.6f;
    constexpr float kFloorCutoffHz = 5000.f;
    // Log walls: half of it comes back, the rounds scatter the rest.
    constexpr float kWallReflectivity = 0.5f;
    // Whoever stands this close to the mouth or the ear is the speaker or the listener, not a wall.
    constexpr float kBodyReach = 100.f;
    constexpr float kRoomLevel = 0.35f;
    constexpr float kWallCutoffHz = 6000.f;
    constexpr float kSamePlaneCosine = 0.95f;
    constexpr float kSamePlaneOffset = 60.f;
    // A slot that lost its surface stays silent this long before another surface takes it.
    constexpr double kSurfaceRestSeconds = 0.25;
    // The line of sight starts and stops short of both heads. Round what blocks it, a way is looked for over the
    // top and by each side, this far from the line (cm), a hand in front of the obstacle; the edge is then closed
    // in on between the last distance that was blocked and the first that was not.
    constexpr float kShadowClearance = 50.f;
    constexpr float kShadowSkin = 10.f;
    constexpr float kShadowReaches[] = { 25.f, 50.f, 100.f, 200.f, 400.f, 800.f };
    constexpr int32 kShadowLooks = 3;
    // A thin wooden partition (a door, a gate of planks) carries this component tag.
    const FName kThinTag(TEXT("VoiceThin"));
    // What reaches the ears is measured over half a second at a time.
    constexpr uint32 kMeterFrames = kPlaybackSampleRate / 2;
    static_assert(kPlaybackSampleRate == FNidalheimSpeechPlaybackBuffer::SampleRate);
    static_assert(kPlaybackSampleRate == FNidalheimVoiceSpatializer::SampleRate);

    // Voice volume (0..1), shared by every pipeline: the setting belongs to the player, not to a
    // character. Written from the game thread (menu), read from the game thread (device start);
    // ma_device_set_master_volume is itself safe against the audio thread.
    float GVoicePlaybackVolume = 1.f;

    // The player's devices, shared by every pipeline. Empty: the Windows default. Game thread only.
    FString GCaptureDeviceId;
    FString GPlaybackDeviceId;

    /** OutId when Id names a device, nullptr (the Windows default) when it is empty or not an id. */
    ma_device_id* ToDeviceId(const FString& Id, ma_device_id& OutId)
    {
        FMemory::Memzero(OutId);
        if (Id.IsEmpty() || Id.Len() >= UE_ARRAY_COUNT(OutId.wasapi)) return nullptr;
        for (int32 Index = 0; Index < Id.Len(); ++Index) OutId.wasapi[Index] = Id[Index];
        return &OutId;
    }
}

UNidalheimVoiceTurnPipelineComponent::UNidalheimVoiceTurnPipelineComponent()
{
    PrimaryComponentTick.bCanEverTick = false;
}

void UNidalheimVoiceTurnPipelineComponent::BeginPlay()
{
    Super::BeginPlay();
    bShuttingDown = false;

    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Voice-turn pipeline started (agent=%s, autoConnect=%d)"), *AgentId, bAutoConnect ? 1 : 0);

    // Audio I/O is miniaudio (WASAPI direct) for both capture and playback: no engine AudioMixer,
    // SynthComponent or SoundWaveProcedural. The capture device is created lazily on push-to-talk;
    // the playback device is created in OnAudioConnected so it is ready for the first
    // {type:"audio"} chunk.
    if (bAutoConnect)
    {
        Connect();
    }
}

void UNidalheimVoiceTurnPipelineComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    bShuttingDown = true;

    if (UWorld* World = GetWorld())
    {
        World->GetTimerManager().ClearTimer(TextReconnectTimer);
    }

    StopAudioCapture();
    TearDownMiniAudioPlayback();

    if (TextWebSocket.IsValid())
    {
        TextWebSocket->Close();
        TextWebSocket.Reset();
    }

    CloseAudioWebSocket();

    Super::EndPlay(EndPlayReason);
}

void UNidalheimVoiceTurnPipelineComponent::Connect()
{
    ConnectTextWebSocket();
    ConnectAudioWebSocket();
}

FString UNidalheimVoiceTurnPipelineComponent::BuildWsUrl(const FString& BaseUrl, const FString& AccessToken,
    const FString& InAgentId, const FString& TokenParam, const FString& AgentParam)
{
    if (BaseUrl.IsEmpty() || AccessToken.IsEmpty()) return BaseUrl;
    FString Url = BaseUrl;
    {
        const TCHAR Joiner = Url.Contains(TEXT("?")) ? TEXT('&') : TEXT('?');
        Url = FString::Printf(TEXT("%s%c%s=%s"), *Url, Joiner, *TokenParam, *FGenericPlatformHttp::UrlEncode(AccessToken));
    }
    if (!InAgentId.IsEmpty())
    {
        Url = FString::Printf(TEXT("%s&%s=%s"), *Url, *AgentParam, *FGenericPlatformHttp::UrlEncode(InAgentId));
    }
    return Url;
}

FString UNidalheimVoiceTurnPipelineComponent::ResolveBaseUrl(const FString& OverrideUrl, const TCHAR* Key, const TCHAR* LegacyKey) const
{
    if (!OverrideUrl.IsEmpty())
    {
        return OverrideUrl;
    }
    const FString Section = ConfigSection.IsEmpty() ? FString(FApp::GetProjectName()) : ConfigSection;
    const FString ConfigPath = FPaths::ProjectConfigDir() / TEXT("DefaultGame.ini");
    FString Value;
    GConfig->GetString(*Section, Key, Value, ConfigPath);
    if (Value.IsEmpty())
    {
        GConfig->GetString(*Section, LegacyKey, Value, ConfigPath);
    }
    return Value;
}

void UNidalheimVoiceTurnPipelineComponent::RequestToken(FNidalheimVoiceTurnTokenReady OnReady)
{
    if (!TokenProvider.IsBound())
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("No TokenProvider bound - cannot get an access token"));
        OnReady.ExecuteIfBound(false, FString());
        return;
    }
    TokenProvider.Execute(MoveTemp(OnReady));
}

void UNidalheimVoiceTurnPipelineComponent::LogResolvedAddress(const FString& WebSocketURL) const
{
    FString URLWithoutScheme = WebSocketURL;
    URLWithoutScheme.RemoveFromStart(TEXT("wss://"));
    URLWithoutScheme.RemoveFromStart(TEXT("ws://"));

    FString HostPort;
    URLWithoutScheme.Split(TEXT("/"), &HostPort, nullptr);
    if (HostPort.IsEmpty())
    {
        HostPort = URLWithoutScheme;
    }

    FString Host;
    HostPort.Split(TEXT(":"), &Host, nullptr);
    if (Host.IsEmpty())
    {
        Host = HostPort;
    }

    ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    if (!SocketSub)
    {
        return;
    }

    const FAddressInfoResult Info = SocketSub->GetAddressInfo(
        *Host,
        nullptr,
        EAddressInfoFlags::Default,
        NAME_None);

    if (Info.ReturnCode == SE_NO_ERROR && Info.Results.Num() > 0)
    {
        const TSharedRef<FInternetAddr>& Addr = Info.Results[0].Address;
        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("DNS resolved: %s -> %s"), *Host, *Addr->ToString(false));
    }
    else
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("DNS resolution failed for %s (error: %d)"), *Host, static_cast<int32>(Info.ReturnCode));
    }
}

void UNidalheimVoiceTurnPipelineComponent::ConnectTextWebSocket()
{
    if (bShuttingDown || bTextConnecting)
    {
        return;
    }
    if (TextWebSocket.IsValid()) // already open (connecting or connected)
    {
        return;
    }

    if (!FModuleManager::Get().IsModuleLoaded("WebSockets"))
    {
        FModuleManager::Get().LoadModule("WebSockets");
    }

    bTextConnecting = true;
    TWeakObjectPtr<UNidalheimVoiceTurnPipelineComponent> WeakSelf(this);
    RequestToken(FNidalheimVoiceTurnTokenReady::CreateLambda(
        [WeakSelf](bool bSuccess, const FString& Token)
        {
            UNidalheimVoiceTurnPipelineComponent* Self = WeakSelf.Get();
            if (!Self) return;
            Self->bTextConnecting = false;
            if (Self->bShuttingDown) return;
            if (!bSuccess || Token.IsEmpty())
            {
                UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Text WebSocket connect aborted - no token, retrying"));
                Self->ScheduleTextReconnect();
                return;
            }
            Self->OpenTextSocketWithToken(Token);
        }));
}

void UNidalheimVoiceTurnPipelineComponent::ConnectAudioWebSocket()
{
    if (!FModuleManager::Get().IsModuleLoaded("WebSockets"))
    {
        FModuleManager::Get().LoadModule("WebSockets");
    }

    bAudioConnecting = true;
    TWeakObjectPtr<UNidalheimVoiceTurnPipelineComponent> WeakSelf(this);
    RequestToken(FNidalheimVoiceTurnTokenReady::CreateLambda(
        [WeakSelf](bool bSuccess, const FString& Token)
        {
            UNidalheimVoiceTurnPipelineComponent* Self = WeakSelf.Get();
            if (!Self || Self->bShuttingDown) return;
            if (!bSuccess || Token.IsEmpty())
            {
                Self->bAudioConnecting = false;
                UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Audio WebSocket connect aborted - no access token"));
                return;
            }
            Self->OpenAudioSocketWithToken(Token);
        }));
}

void UNidalheimVoiceTurnPipelineComponent::OpenTextSocketWithToken(const FString& AccessToken)
{
    const FString BaseUrl = ResolveBaseUrl(TextBaseUrl, TEXT("WebsocketTextBaseUrl"), TEXT("WebsocketTextEndpoint"));
    if (BaseUrl.IsEmpty())
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("WebsocketTextBaseUrl not configured (set TextBaseUrl or [%s] WebsocketTextBaseUrl in DefaultGame.ini)"),
            ConfigSection.IsEmpty() ? FApp::GetProjectName() : *ConfigSection);
        return;
    }

    const FString Url = BuildWsUrl(BaseUrl, AccessToken, AgentId, TokenQueryParam, AgentQueryParam);

    TextWebSocket = FWebSocketsModule::Get().CreateWebSocket(Url, FString());
    TextWebSocket->OnConnected().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnTextConnected);
    TextWebSocket->OnConnectionError().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnTextConnectionError);
    TextWebSocket->OnClosed().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnTextClosed);
    TextWebSocket->OnMessage().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnTextMessageReceived);

    LogResolvedAddress(BaseUrl);
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Connecting text WebSocket (auth'd) to base: %s"), *BaseUrl);
    TextWebSocket->Connect();
}

void UNidalheimVoiceTurnPipelineComponent::OpenAudioSocketWithToken(const FString& AccessToken)
{
    if (bShuttingDown) return;
    const FString BaseUrl = ResolveBaseUrl(AudioBaseUrl, TEXT("WebsocketAudioBaseUrl"), TEXT("WebsocketAudioEndpoint"));
    if (BaseUrl.IsEmpty())
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("WebsocketAudioBaseUrl not configured (set AudioBaseUrl or [%s] WebsocketAudioBaseUrl in DefaultGame.ini)"),
            ConfigSection.IsEmpty() ? FApp::GetProjectName() : *ConfigSection);
        return;
    }

    const FString Url = BuildWsUrl(BaseUrl, AccessToken, AgentId, TokenQueryParam, AgentQueryParam);

    CloseAudioWebSocket();
    bAudioConnecting = true;
    {
        FScopeLock Lock(&AudioWsSendCS);
        AudioWebSocket = FWebSocketsModule::Get().CreateWebSocket(Url, FString());
    }
    AudioWebSocket->OnConnected().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnAudioConnected);
    AudioWebSocket->OnConnectionError().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnAudioConnectionError);
    AudioWebSocket->OnClosed().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnAudioClosed);
    AudioWebSocket->OnMessage().AddUObject(this, &UNidalheimVoiceTurnPipelineComponent::OnAudioMessageReceived);

    LogResolvedAddress(BaseUrl);
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Connecting audio WebSocket (auth'd) to base: %s"), *BaseUrl);
    AudioWebSocket->Connect();
}

void UNidalheimVoiceTurnPipelineComponent::CloseAudioWebSocket()
{
    FScopeLock Lock(&AudioWsSendCS);
    if (!AudioWebSocket) return;
    // A late close/message from the old socket must not reset a newer agent's audio.
    AudioWebSocket->OnConnected().RemoveAll(this);
    AudioWebSocket->OnConnectionError().RemoveAll(this);
    AudioWebSocket->OnClosed().RemoveAll(this);
    AudioWebSocket->OnMessage().RemoveAll(this);
    AudioWebSocket->Close();
    AudioWebSocket.Reset();
}

void UNidalheimVoiceTurnPipelineComponent::RequestReconnect(bool bTextChannel)
{
    if (bShuttingDown) return;

    TWeakObjectPtr<UNidalheimVoiceTurnPipelineComponent> WeakSelf(this);
    RequestToken(FNidalheimVoiceTurnTokenReady::CreateLambda(
        [WeakSelf, bTextChannel](bool bSuccess, const FString& Token)
        {
            UNidalheimVoiceTurnPipelineComponent* Self = WeakSelf.Get();
            if (!Self || Self->bShuttingDown) return;
            if (!bSuccess || Token.IsEmpty())
            {
                UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Reconnect aborted - no access token"));
                return;
            }
            if (bTextChannel) Self->OpenTextSocketWithToken(Token);
            else Self->OpenAudioSocketWithToken(Token);
        }));
}

void UNidalheimVoiceTurnPipelineComponent::ScheduleTextReconnect()
{
    if (bShuttingDown)
    {
        return;
    }
    UWorld* World = GetWorld();
    if (!World)
    {
        return;
    }
    // Single flight: one pending attempt at a time (close + error can fire together).
    if (World->GetTimerManager().IsTimerActive(TextReconnectTimer))
    {
        return;
    }
    World->GetTimerManager().SetTimer(TextReconnectTimer, this,
        &UNidalheimVoiceTurnPipelineComponent::ConnectTextWebSocket, TextReconnectDelaySeconds, /*bLoop*/ false);
}

void UNidalheimVoiceTurnPipelineComponent::SendRawJson(const FString& Json)
{
    if (TrySendRawJson(Json))
    {
        return;
    }
    // Text channel down: keep the message, it is sent on the next OnTextConnected.
    PendingTextSends.Add(Json);
    ScheduleTextReconnect();
}

bool UNidalheimVoiceTurnPipelineComponent::TrySendRawJson(const FString& Json)
{
    if (!IsTextChannelConnected())
    {
        return false;
    }
    TextWebSocket->Send(Json);
    return true;
}

void UNidalheimVoiceTurnPipelineComponent::FlushPendingTextSends()
{
    if (PendingTextSends.Num() == 0 || !IsTextChannelConnected())
    {
        return;
    }
    for (const FString& Message : PendingTextSends)
    {
        TextWebSocket->Send(Message);
    }
    PendingTextSends.Reset();
}

bool UNidalheimVoiceTurnPipelineComponent::IsTextChannelConnected() const
{
    return TextWebSocket.IsValid() && TextWebSocket->IsConnected();
}

void UNidalheimVoiceTurnPipelineComponent::SetAgentId(const FString& NewAgentId)
{
    if (NewAgentId.IsEmpty() || NewAgentId == AgentId)
    {
        return;
    }

    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Switching agent: %s -> %s"), *AgentId, *NewAgentId);
    AgentId = NewAgentId;
    ResetSpeechPlayback();

    if (TextWebSocket.IsValid())
    {
        TextWebSocket->Close();
        TextWebSocket.Reset();
    }
    CloseAudioWebSocket();

    // Text: the reconnect loop reopens with the new agent id. Audio: a single reconnection.
    bAudioReconnectAttempted = false;
    ScheduleTextReconnect();
    RequestReconnect(false);
}

void UNidalheimVoiceTurnPipelineComponent::SendMessage(const FString& Message)
{
    // NEVER queued: a player's text replayed after a reconnect would arrive out of context
    // (a ghost answer several seconds later). Connection down -> the message is lost and the
    // player retries; only technical messages (sync, clear...) are queued.
    if (TrySendRawJson(Message))
    {
        return;
    }
    UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("User message dropped (text WebSocket down), reconnecting"));
    ScheduleTextReconnect();
}

void UNidalheimVoiceTurnPipelineComponent::SendClearHistory()
{
    SendRawJson(TEXT("{\"type\":\"clear_history\"}"));
}

// Free-function callback invoked by miniaudio's internal audio thread for each captured chunk.
// We send directly from this thread - IWebSocket queues sends in a thread-safe internal buffer,
// and an FCriticalSection around the Send serialises with COMMIT (game thread). This avoids an
// AsyncTask -> game-thread hop which, at 50+ dispatches/sec, was the main suspect for a
// multi-second backlog observed server-side.
static void NidalheimMiniaudioCaptureCallback(ma_device* pDevice, void* /*pOutput*/, const void* pInput, ma_uint32 frameCount)
{
    if (!pDevice || !pInput || frameCount == 0) return;
    UNidalheimVoiceTurnPipelineComponent* Owner = static_cast<UNidalheimVoiceTurnPipelineComponent*>(pDevice->pUserData);
    if (!Owner) return;

    const SIZE_T NumBytes = static_cast<SIZE_T>(frameCount) * sizeof(int16);
    TArray<uint8> Raw;
    Raw.Append(static_cast<const uint8*>(pInput), static_cast<int32>(NumBytes));
    FString Base64 = FBase64::Encode(Raw);

    Owner->SendAudioBase64(Base64);
}

void UNidalheimVoiceTurnPipelineComponent::StartAudioCapture()
{
    if (bIsCapturingAudio)
    {
        return;
    }

    if (!AudioWebSocket.IsValid() || !AudioWebSocket->IsConnected())
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("Audio WebSocket not connected, cannot start capture"));
        return;
    }

    if (MiniAudioDevice)
    {
        // Stale device from a previous capture cycle that didn't clean up.
        ma_device* Stale = static_cast<ma_device*>(MiniAudioDevice);
        ma_device_uninit(Stale);
        FMemory::Free(MiniAudioDevice);
        MiniAudioDevice = nullptr;
    }

    const ma_uint32 CaptureRate = static_cast<ma_uint32>(FMath::Clamp(CaptureSampleRate, 8000, 96000));

    ma_device_config Config = ma_device_config_init(ma_device_type_capture);
    Config.capture.format = ma_format_s16;
    Config.capture.channels = kCaptureChannels;
    Config.sampleRate = CaptureRate;
    Config.dataCallback = &NidalheimMiniaudioCaptureCallback;
    Config.pUserData = this;

    // Tell miniaudio we care about latency, not battery. Affects internal
    // defaults; redundant with our explicit period sizing but cheap insurance.
    Config.performanceProfile = ma_performance_profile_low_latency;

    // 20 ms periods x 2 = ~40 ms audio-thread budget. WASAPI exclusive adds
    // ~3-5 ms below that, total capture latency lands ~25-30 ms. We tried
    // 5 ms periods first but that put 200 sends/sec into UE's WebSocket
    // pipeline, which appears to backlog under PIE load (multi-second
    // chunk arrival lag observed on server). 50 sends/sec at 20 ms periods
    // is the same throughput UAudioCaptureComponent used to push at, and
    // gives us margin while keeping latency well under perceptual threshold.
    Config.periodSizeInFrames = CaptureRate / 50;
    Config.periods = 2;

    // Try exclusive first for minimum latency. If the mic doesn't support it
    // (some HFP Bluetooth, some virtual devices) or another app already holds
    // exclusive, fall back to shared so capture still works. While in
    // exclusive, no other app (Discord, Teams, browser) can use the mic.
    Config.capture.shareMode = ma_share_mode_exclusive;

    // WASAPI-specific tuning. usage=games hints Avrt API to put the audio
    // thread on the "Games" task scheduling class (real-time priority,
    // resists priority inversion). noAutoStreamRouting prevents the device
    // from being silently rebuilt by the OS on default-device changes -
    // we manage that ourselves on push-to-talk start. noHardwareOffloading
    // disables WASAPI's hardware offload path, which on some sound cards
    // adds an extra buffering layer.
    Config.wasapi.usage = ma_wasapi_usage_games;
    Config.wasapi.noAutoStreamRouting = MA_TRUE;
    Config.wasapi.noHardwareOffloading = MA_TRUE;

    void* DeviceMem = FMemory::Malloc(sizeof(ma_device));
    if (!DeviceMem)
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio: failed to allocate device storage"));
        return;
    }

    ma_device* Device = static_cast<ma_device*>(DeviceMem);
    ma_device_id ChosenId;
    Config.capture.pDeviceID = ToDeviceId(GCaptureDeviceId, ChosenId);
    bool bExclusiveMode = true;
    ma_result InitResult = ma_device_init(NULL, &Config, Device);
    if (InitResult != MA_SUCCESS)
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("miniaudio: WASAPI exclusive mode failed (result=%d), falling back to shared"),
            static_cast<int32>(InitResult));
        Config.capture.shareMode = ma_share_mode_shared;
        InitResult = ma_device_init(NULL, &Config, Device);
        bExclusiveMode = false;
    }
    if (InitResult != MA_SUCCESS && Config.capture.pDeviceID)
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("miniaudio: chosen microphone unavailable (result=%d), falling back to the Windows default"),
            static_cast<int32>(InitResult));
        Config.capture.pDeviceID = nullptr;
        InitResult = ma_device_init(NULL, &Config, Device);
    }

    if (InitResult != MA_SUCCESS)
    {
        FMemory::Free(DeviceMem);
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio: ma_device_init failed in both exclusive and shared (result=%d)"),
            static_cast<int32>(InitResult));
        return;
    }

    if (ma_device_start(Device) != MA_SUCCESS)
    {
        ma_device_uninit(Device);
        FMemory::Free(DeviceMem);
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio: ma_device_start failed"));
        return;
    }

    MiniAudioDevice = DeviceMem;
    bIsCapturingAudio = true;
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("miniaudio capture started on '%s' (WASAPI %s, %u Hz mono PCM16, period=%u frames)"),
        UTF8_TO_TCHAR(Device->capture.name),
        bExclusiveMode ? TEXT("exclusive") : TEXT("shared"),
        CaptureRate, Config.periodSizeInFrames);
}

void UNidalheimVoiceTurnPipelineComponent::StopAudioCapture()
{
    if (!bIsCapturingAudio && !MiniAudioDevice)
    {
        return;
    }

    if (MiniAudioDevice)
    {
        ma_device* Device = static_cast<ma_device*>(MiniAudioDevice);
        ma_device_stop(Device);
        ma_device_uninit(Device);
        FMemory::Free(MiniAudioDevice);
        MiniAudioDevice = nullptr;
    }

    bIsCapturingAudio = false;
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("miniaudio capture stopped"));
}

void UNidalheimVoiceTurnPipelineComponent::CommitAudioBuffer()
{
    FScopeLock Lock(&AudioWsSendCS);
    if (!AudioWebSocket.IsValid() || !AudioWebSocket->IsConnected())
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Cannot commit audio buffer - WebSocket not connected"));
        return;
    }

    AudioWebSocket->Send(TEXT("COMMIT"));
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Audio buffer committed - requesting AI response"));
}

void UNidalheimVoiceTurnPipelineComponent::SendAudioBase64(const FString& Base64)
{
    FScopeLock Lock(&AudioWsSendCS);
    if (!bIsCapturingAudio || !AudioWebSocket.IsValid() || !AudioWebSocket->IsConnected())
    {
        return;
    }

    AudioWebSocket->Send(Base64);
}

void UNidalheimVoiceTurnPipelineComponent::OnTextConnected()
{
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Text WebSocket connected"));

    // Everything requested while the socket was down goes out now (clear_history, syncs...).
    FlushPendingTextSends();

    // The backend is back: the audio channel gave up after one attempt, bring it back too, or replies stay silent.
    if (!bAudioConnecting && !(AudioWebSocket.IsValid() && AudioWebSocket->IsConnected()))
    {
        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Text channel back with audio down - reconnecting audio"));
        bAudioReconnectAttempted = false;
        ConnectAudioWebSocket();
    }

    // The host pushes its own state snapshots from here.
    OnTextChannelConnected.Broadcast();
}

void UNidalheimVoiceTurnPipelineComponent::OnTextConnectionError(const FString& Error)
{
    UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Text WebSocket error: %s - retrying"), *Error);
    TextWebSocket.Reset();
    ScheduleTextReconnect();
}

void UNidalheimVoiceTurnPipelineComponent::OnTextClosed(int32 StatusCode, const FString& Reason, bool bWasClean)
{
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Text WebSocket closed: %d - %s (clean=%d) - retrying"), StatusCode, *Reason, bWasClean ? 1 : 0);

    TextWebSocket.Reset();
    ScheduleTextReconnect();
}

void UNidalheimVoiceTurnPipelineComponent::OnTextMessageReceived(const FString& Message)
{
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Text message received: %s"), *Message);

    // A typed JSON server event is forwarded to the host and never shown as dialogue.
    if (TryForwardTypedEvent(ENidalheimVoiceTurnChannel::Text, Message)) return;

    OnMessageReceived.Broadcast(Message);
}

bool UNidalheimVoiceTurnPipelineComponent::TryForwardTypedEvent(ENidalheimVoiceTurnChannel Channel, const FString& Message)
{
    // Server events arrive as JSON ({"type":...}); a normal reply on the text channel is plain text.
    if (!Message.StartsWith(TEXT("{"))) return false;

    TSharedPtr<FJsonObject> Json;
    const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Message);
    if (!FJsonSerializer::Deserialize(Reader, Json) || !Json.IsValid()) return false;

    FString Type;
    if (!Json->TryGetStringField(TEXT("type"), Type)) return false;

    OnUnhandledServerEvent.Broadcast(Channel, Type, Message);
    return true;
}

void UNidalheimVoiceTurnPipelineComponent::OnAudioConnected()
{
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Audio WebSocket connected - ready for push-to-talk"));
    bAudioConnecting = false;
    bAudioReconnectAttempted = false;

    EnsureMiniAudioPlaybackStarted();
    ResetSpeechPlayback();

    // The backend opens its speech-to-text at the rate declared here. Without this it stays in
    // "STT waiting for audio_config" and our PCM chunks pile up in a pre-config buffer that never
    // gets flushed: no transcript, no LLM, no TTS reply. The rate matches what miniaudio is
    // configured to emit; miniaudio resamples internally from whatever the device's native rate
    // is, so this declaration stays valid regardless of the user's mic.
    if (AudioWebSocket.IsValid() && AudioWebSocket->IsConnected())
    {
        const int32 CaptureRate = FMath::Clamp(CaptureSampleRate, 8000, 96000);

        const TSharedRef<FJsonObject> ConfigJson = MakeShared<FJsonObject>();
        ConfigJson->SetStringField(TEXT("type"), TEXT("audio_config"));
        ConfigJson->SetNumberField(TEXT("sample_rate"), CaptureRate);
        ConfigJson->SetStringField(TEXT("device"), TEXT("miniaudio WASAPI"));
        ConfigJson->SetBoolField(TEXT("bluetooth_hfp"), false);

        FString ConfigStr;
        const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&ConfigStr);
        FJsonSerializer::Serialize(ConfigJson, Writer);
        {
            FScopeLock Lock(&AudioWsSendCS);
            AudioWebSocket->Send(ConfigStr);
        }

        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Sent audio_config: rate=%d"), CaptureRate);
    }
}

void UNidalheimVoiceTurnPipelineComponent::OnAudioConnectionError(const FString& Error)
{
    bAudioConnecting = false;
    ResetSpeechPlayback();
    UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("Audio WebSocket error: %s"), *Error);
}

void UNidalheimVoiceTurnPipelineComponent::OnAudioClosed(int32 StatusCode, const FString& Reason, bool bWasClean)
{
    bAudioConnecting = false;
    ResetSpeechPlayback();
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Audio WebSocket closed: %d - %s (clean=%d)"), StatusCode, *Reason, bWasClean ? 1 : 0);

    if (bShuttingDown || bAudioReconnectAttempted) return;
    bAudioReconnectAttempted = true;

    CloseAudioWebSocket();
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Attempting audio WebSocket reconnect after close"));
    RequestReconnect(false);
}

void UNidalheimVoiceTurnPipelineComponent::OnAudioMessageReceived(const FString& Message)
{
    TSharedPtr<FJsonObject> JsonObject;
    TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Message);

    if (!FJsonSerializer::Deserialize(Reader, JsonObject) || !JsonObject.IsValid())
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("Failed to parse audio message JSON"));
        return;
    }

    FString Type;
    if (!JsonObject->TryGetStringField(TEXT("type"), Type))
    {
        return;
    }

    if (Type == TEXT("text"))
    {
        FString TextData;
        if (JsonObject->TryGetStringField(TEXT("data"), TextData))
        {
            UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT(">>> NPC RESPONSE: %s"), *TextData);
            OnMessageReceived.Broadcast(TextData);
        }
    }
    else if (Type == TEXT("error"))
    {
        FString ErrorMsg;
        if (JsonObject->TryGetStringField(TEXT("message"), ErrorMsg))
        {
            UE_LOG(LogNidalheimVoiceTurn, Error, TEXT(">>> SERVER ERROR: %s"), *ErrorMsg);
        }
    }
    else if (Type == TEXT("user_transcript"))
    {
        FString TranscriptData;
        if (JsonObject->TryGetStringField(TEXT("data"), TranscriptData))
        {
            UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT(">>> USER TRANSCRIPT: %s"), *TranscriptData);
            OnUserTranscription.Broadcast(TranscriptData);
        }
    }
    else if (Type == TEXT("user_transcript_partial"))
    {
        // Live interim transcript: part of the protocol, not surfaced (nor forwarded to the host).
    }
    else if (Type == TEXT("audio_start"))
    {
        FString RequestId, Encoding;
        double SampleRate = 0, Channels = 0;
        const bool bValid = JsonObject->TryGetStringField(TEXT("request_id"), RequestId) && !RequestId.IsEmpty()
            && JsonObject->TryGetNumberField(TEXT("sample_rate"), SampleRate) && SampleRate == kPlaybackSampleRate
            && JsonObject->TryGetNumberField(TEXT("channels"), Channels) && Channels == kPlaybackChannels
            && JsonObject->TryGetStringField(TEXT("encoding"), Encoding) && Encoding == TEXT("pcm_s16le");
        ActiveAudioRequestId = RequestId;
        bRejectAudioReply = !bValid;
        if (!bValid)
        {
            UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("Rejected TTS response with invalid PCM format or request id"));
            return;
        }
        LastSpeechTag = LastSpeechTag == MAX_uint32 ? 1 : LastSpeechTag + 1;
        FString Speaker;
        JsonObject->TryGetStringField(TEXT("speaker"), Speaker);
        SpeechSpeakers.Emplace(LastSpeechTag, Speaker);
        if (SpeechSpeakers.Num() > 64) SpeechSpeakers.RemoveAt(0);
        if (SpeechPlaybackBuffer) SpeechPlaybackBuffer->BeginSpeech(true, LastSpeechTag);
    }
    else if (Type == TEXT("audio_end"))
    {
        FString RequestId;
        if (JsonObject->TryGetStringField(TEXT("request_id"), RequestId) && RequestId == ActiveAudioRequestId)
        {
            if (SpeechPlaybackBuffer) SpeechPlaybackBuffer->EndSpeech();
            ActiveAudioRequestId.Reset();
            bRejectAudioReply = false;
        }
    }
    else if (Type == TEXT("audio"))
    {
        FString AudioBase64;
        if (!JsonObject->TryGetStringField(TEXT("data"), AudioBase64)) return;

        FString RequestId;
        JsonObject->TryGetStringField(TEXT("request_id"), RequestId);
        if (bRejectAudioReply || RequestId != ActiveAudioRequestId || !SpeechPlaybackBuffer) return;

        TArray<uint8> AudioData;
        // Bound decoding too, not only the queue. Old servers without request IDs remain supported.
        const int64 MaxBase64Length = FNidalheimSpeechPlaybackBuffer::MaxQueuedFrames * sizeof(int16) * 4 / 3 + 4;
        if (AudioBase64.Len() > MaxBase64Length || !FBase64::Decode(AudioBase64, AudioData) ||
            !SpeechPlaybackBuffer->Enqueue(MoveTemp(AudioData), FPlatformTime::Seconds()))
        {
            bRejectAudioReply = true;
            SpeechPlaybackBuffer->Reset();
            UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("TTS response cancelled: invalid PCM or playback queue limit exceeded (120 s / 2048 chunks)"));
        }
    }
    else
    {
        // Anything else is the host game's business (the backend sends the same typed events on both channels).
        OnUnhandledServerEvent.Broadcast(ENidalheimVoiceTurnChannel::Audio, Type, Message);
    }
}

// What the playback callback needs. Outlives the device; no UObject access on the audio thread.
/** A surface that sends the voice back: the ground, or a wall found around the speaker or the listener. */
struct FNidalheimVoiceSurface
{
    FVector Point = FVector::ZeroVector;
    FVector Normal = FVector::UpVector;
    float Reflectivity = 0.f;
    float CutoffHz = FNidalheimVoiceSpatializer::OpenCutoffHz;
    bool bLive = false;
    double FreeAt = 0.;
};

/** What the place does to one speech. Game thread only. */
struct FNidalheimVoicePlace
{
    uint32 Tag = 0;
    FNidalheimVoiceSurface Surfaces[FNidalheimVoiceScene::MaxReflections];
    FNidalheimVoiceSpatializer::FShadow Shadow;
    FNidalheimVoiceSpatializer::FShadow ShadowGoal;
    float RoomLevel = 0.f;
    float RoomSeconds = 0.4f;
    double TracedAt = -1.e9;
    bool bFresh = true;
    FNidalheimVoiceScene Scene;
};

struct FNidalheimPlaybackContext
{
    FNidalheimSpeechPlaybackBuffer* Buffer = nullptr;
    FNidalheimVoiceSpatializer Spatializer;
    // Game thread only.
    FNidalheimVoicePlace Places[2];
    // Audio thread only: what went to each ear since the last measure.
    double MeterSquares[2] = { 0., 0. };
    float MeterPeak = 0.f;
    uint32 MeterFrames = 0;
    // The last measure, for whoever asks: mean square at each ear and loudest sample, in 16-bit units.
    std::atomic<float> HeardSquare[2] = { 0.f, 0.f };
    std::atomic<float> HeardPeak{ 0.f };
};

/** How the voice at Source reaches the listener, given what was found of the place. */
static FNidalheimVoiceScene ComposeVoiceScene(const FNidalheimVoiceSpatializer::FSource& Source, const FNidalheimVoiceSpatializer::FListener& Listener,
    const FNidalheimVoiceSpatializer::FRange& Range, const FNidalheimVoicePlace& Place)
{
    FNidalheimVoiceScene Scene;
    Scene.Direct = FNidalheimVoiceSpatializer::DirectPath(Source, Listener, Range, Place.Shadow);
    Scene.BodyDb = FNidalheimVoiceSpatializer::BodyAt(static_cast<float>(FVector::Dist(Source.Location, Listener.Location)));
    Scene.RoomLevel = Place.RoomLevel;
    Scene.RoomSeconds = Place.RoomSeconds;
    for (int32 Slot = 0; Slot < FNidalheimVoiceScene::MaxReflections; ++Slot)
    {
        const FNidalheimVoiceSurface& Surface = Place.Surfaces[Slot];
        FVector Bounce;
        float Length = 0.f;
        if (Surface.bLive && FNidalheimVoiceSpatializer::ReflectionPoint(Source.Location, Listener.Location, Surface.Point, Surface.Normal, Bounce, Length))
        {
            Scene.Reflections[Slot] = FNidalheimVoiceSpatializer::ReflectedPath(Source, Bounce, Length, Listener, Range, Surface.Reflectivity, Surface.CutoffHz);
        }
    }
    return Scene;
}

/** Degrees a sound arrives above (or below) the level of the ears. */
static float RiseOf(const FNidalheimVoicePath& Path)
{
    const float Size = Path.Arrival.Size();
    return Size > KINDA_SMALL_NUMBER ? FMath::RadiansToDegrees(FMath::Asin(FMath::Clamp(Path.Arrival.Z / Size, -1.f, 1.f))) : 0.f;
}

static void LogVoiceScene(const FString& Speaker, const FNidalheimVoicePlace& Place)
{
    const FNidalheimVoicePath& Direct = Place.Scene.Direct;
    FString Bounces;
    for (int32 Slot = 0; Slot < FNidalheimVoiceScene::MaxReflections; ++Slot)
    {
        const FNidalheimVoicePath& Path = Place.Scene.Reflections[Slot];
        if (Path.Gain > 0.f)
        {
            Bounces += FString::Printf(TEXT(" [%s %.1f dB, +%.1f ms, side %+.2f, rise %+.0f, highs %.1f dB]"), Slot == 0 ? TEXT("ground") : TEXT("wall"),
                20.f * FMath::LogX(10.f, Path.Gain), Path.Delay * 1000.f, Path.Arrival.Y, RiseOf(Path), 20.f * FMath::LogX(10.f, FMath::Max(Path.Highs, 1.e-4f)));
        }
    }
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Voice of '%s': %.1f dB, ahead %+.2f, side %+.2f, rise %+.0f, cutoff %.0f Hz, highs %.1f dB, shadow %.1f dB (+%.1f dB highs), body %.1f dB, room %.2f (%.2f s); bounces:%s"),
        *Speaker, Direct.Gain > 0.f ? 20.f * FMath::LogX(10.f, Direct.Gain) : -120.f, Direct.Arrival.X, Direct.Arrival.Y, RiseOf(Direct), Direct.CutoffHz,
        20.f * FMath::LogX(10.f, FMath::Max(Direct.Highs, 1.e-4f)), Place.Shadow.Db, Place.Shadow.HighsDb, Place.Scene.BodyDb, Place.Scene.RoomLevel,
        Place.Scene.RoomSeconds, Bounces.IsEmpty() ? TEXT(" none") : *Bounces);
}

static TAutoConsoleVariable<int32> CVarNidalheimVoiceScene(
    TEXT("NidalheimVoice.LogScene"), 0,
    TEXT("1: log once a second how the playing voice reaches the listener (direct path, reflections, room) and how loud it gets to each ear."));

static TAutoConsoleVariable<int32> CVarNidalheimVoiceSilent(
    TEXT("NidalheimVoice.Silent"), 0,
    TEXT("1: the voice is placed, rendered and measured as usual, but nothing is sent to the speakers."));

/** The bodies at Location, and what they carry, stop no sound of their own. */
static void IgnoreBodiesAt(const UWorld& World, const FVector& Location, FCollisionQueryParams& Params)
{
    TArray<FOverlapResult> Bodies;
    World.OverlapMultiByObjectType(Bodies, Location, FQuat::Identity, FCollisionObjectQueryParams(ECC_Pawn), FCollisionShape::MakeSphere(kBodyReach));
    for (const FOverlapResult& Body : Bodies)
    {
        AActor* Actor = Body.GetActor();
        if (!Actor) continue;
        TArray<AActor*> Carried;
        Actor->GetAttachedActors(Carried, true, true);
        Params.AddIgnoredActor(Actor);
        Params.AddIgnoredActors(Carried);
    }
}

/** The player's ears: where the view is, and what the rays must not stop on (the player and what he carries). */
static bool ListenerOf(const UWorld& World, const AActor* Owner, FNidalheimVoiceSpatializer::FListener& OutListener, FCollisionQueryParams& OutAround)
{
    APlayerController* Controller = World.GetFirstPlayerController();
    if (!Controller) return false;
    FRotator Rotation;
    Controller->GetPlayerViewPoint(OutListener.Location, Rotation);
    const FRotationMatrix Facing(Rotation);
    OutListener.Forward = Facing.GetScaledAxis(EAxis::X);
    OutListener.Right = Facing.GetScaledAxis(EAxis::Y);
    OutListener.Up = Facing.GetScaledAxis(EAxis::Z);
    OutAround = FCollisionQueryParams(SCENE_QUERY_STAT(NidalheimVoicePlace), false, Owner);
    if (const APawn* ListenerPawn = Controller->GetPawn())
    {
        TArray<AActor*> Carried;
        ListenerPawn->GetAttachedActors(Carried, true, true);
        OutAround.AddIgnoredActor(ListenerPawn);
        OutAround.AddIgnoredActors(Carried);
    }
    return true;
}

/**
 * What stands between the two, as the voice meets it: nothing, an obstacle it gets round (over the top, by either
 * side), or one it has to come through. What stops the eye stops the voice: walls, houses, the rampart, the gate,
 * the ground. Characters do not, nor the volumes that only detect who comes near.
 */
static FNidalheimVoiceSpatializer::FShadow MeasureShadow(const UWorld& World, const FVector& Listener, const FVector& Source, const FCollisionQueryParams& Params)
{
    using FShadow = FNidalheimVoiceSpatializer::FShadow;
    const FVector Along = Source - Listener;
    const double Length = Along.Size();
    if (Length <= 2. * kShadowClearance) return FShadow();
    const FVector Direction = Along / Length;
    const FVector Start = Listener + Direction * kShadowClearance;
    const FVector End = Source - Direction * kShadowClearance;
    FHitResult Near;
    if (!World.LineTraceSingleByChannel(Near, Start, End, ECC_Visibility, Params)) return FShadow();
    FHitResult Far;
    const FVector Front = Near.ImpactPoint;
    const FVector Back = World.LineTraceSingleByChannel(Far, End, Start, ECC_Visibility, Params) ? FVector(Far.ImpactPoint) : Front;

    const auto Clear = [&](const FVector& From, const FVector& To)
    {
        return !World.LineTraceTestByChannel(From, To, ECC_Visibility, Params);
    };
    // The way round at Reach cm off the line of sight: up to the edge in front of the obstacle, across it, down to the speaker.
    const auto WayRound = [&](const FVector& Way, float Reach, float& OutDetour)
    {
        const FVector First = Front - Direction * kShadowSkin + Way * Reach;
        const FVector Last = Back + Direction * kShadowSkin + Way * Reach;
        if (!Clear(Start, First) || !Clear(First, Last) || !Clear(Last, End)) return false;
        OutDetour = static_cast<float>(FVector::Dist(Start, First) + FVector::Dist(First, Last) + FVector::Dist(Last, End) - FVector::Dist(Start, End));
        return true;
    };

    const FVector Side = FVector::CrossProduct(Direction, FVector::UpVector).GetSafeNormal();
    const FVector Over = Side.IsNearlyZero() ? FVector::ForwardVector : FVector::CrossProduct(Side, Direction);
    TArray<float, TInlineAllocator<3>> Detours;
    for (const FVector& Way : { Over, Side, -Side })
    {
        float Blocked = 0.f;
        for (const float Reach : kShadowReaches)
        {
            float Detour = 0.f;
            if (Way.IsNearlyZero() || !WayRound(Way, Reach, Detour))
            {
                Blocked = Reach;
                continue;
            }
            float Open = Reach;
            for (int32 Look = 0; Look < kShadowLooks; ++Look)
            {
                const float Middle = 0.5f * (Blocked + Open);
                float Closer = 0.f;
                if (WayRound(Way, Middle, Closer))
                {
                    Open = Middle;
                    Detour = Closer;
                }
                else
                {
                    Blocked = Middle;
                }
            }
            Detours.Add(Detour);
            break;
        }
    }
    if (!Detours.IsEmpty()) return FNidalheimVoiceSpatializer::ShadowBehind(Detours);
    const UPrimitiveComponent* Barrier = Near.GetComponent();
    return Barrier && Barrier->ComponentHasTag(kThinTag) ? FNidalheimVoiceSpatializer::ShadowThin() : FNidalheimVoiceSpatializer::ShadowThrough();
}

static bool SamePlane(const FVector& PointA, const FVector& NormalA, const FVector& PointB, const FVector& NormalB)
{
    return FVector::DotProduct(NormalA, NormalB) >= kSamePlaneCosine && FMath::Abs(FVector::DotProduct(PointB - PointA, NormalA)) <= kSamePlaneOffset;
}

/** Looks for the ground and the walls that can send the voice from Source to the listener, and keeps each in its slot. */
static void TraceVoicePlace(const UWorld& World, const FVector& Source, const FVector& Listener, const FNidalheimVoiceSpatializer::FRange& Range,
    const FCollisionQueryParams& Params, double Now, FNidalheimVoicePlace& Place)
{
    // What stops the eye stops the voice: walls, houses, the rampart, the gate, the ground. Volumes that only
    // detect who comes near (a villager's talking range) stop nothing.
    const auto Trace = [&](const FVector& From, const FVector& To, FHitResult& Hit)
    {
        return World.LineTraceSingleByChannel(Hit, From, To, ECC_Visibility, Params);
    };
    const auto Clear = [&](const FVector& From, const FVector& To)
    {
        return !World.LineTraceTestByChannel(From, To, ECC_Visibility, Params);
    };

    FHitResult Hit;
    const bool bRoof = Trace(Source, Source + FVector::UpVector * kRoofReach, Hit);

    // The ground: the voice bounces where the mirror law puts it between the two, on what lies there under their
    // line of sight (snow, a floor, the planks of the rampart walk), and only if both see that spot. The height of
    // the ground is first taken from under the listener, then from under the speaker (one may stand on a platform).
    FNidalheimVoiceSurface& Ground = Place.Surfaces[0];
    Ground.bLive = false;
    const FVector Span = (Listener - Source) * FVector(1., 1., 0.);
    for (const FVector& Feet : { Listener, Source })
    {
        FHitResult Under;
        if (Ground.bLive || !Trace(Feet, Feet - FVector::UpVector * kGroundReach, Under)) continue;
        FVector Level = Under.ImpactPoint;
        FVector Bounce;
        float Length = 0.f;
        for (int32 Look = 0; Look < kGroundLooks && FNidalheimVoiceSpatializer::ReflectionPoint(Source, Listener, Level, FVector::UpVector, Bounce, Length); ++Look)
        {
            const double Along = FMath::Clamp(FVector::DotProduct(Bounce - Source, Span) / FMath::Max(Span.SizeSquared(), 1.), 0., 1.);
            const FVector Above(Bounce.X, Bounce.Y, FMath::Lerp(Source.Z, Listener.Z, Along));
            FHitResult There;
            if (!Trace(Above, Bounce - FVector::UpVector * kGroundSlack, There) || There.ImpactNormal.Z < kGroundNormalZ) break;
            if (FMath::Abs(There.ImpactPoint.Z - Bounce.Z) > kGroundTolerance)
            {
                Level = There.ImpactPoint;
                continue;
            }
            const FVector Spot = There.ImpactPoint + FVector::UpVector * kGroundClearance;
            if (Clear(Source, Spot) && Clear(Listener, Spot))
            {
                // Fresh snow outdoors, wood under a roof.
                const bool bSheltered = Trace(Spot, Spot + FVector::UpVector * kRoofReach, Hit);
                Ground.bLive = true;
                Ground.Point = There.ImpactPoint;
                Ground.Normal = FVector::UpVector;
                Ground.Reflectivity = bSheltered ? kFloorReflectivity : kSnowReflectivity;
                Ground.CutoffHz = bSheltered ? kFloorCutoffHz : kSnowCutoffHz;
            }
            break;
        }
    }

    struct FCandidate
    {
        FVector Point;
        FVector Normal;
        float Score;
    };
    TArray<FCandidate, TInlineAllocator<16>> Candidates;
    int32 WallsNearSource = 0;
    float WallDistance = 0.f;
    const float Raised = FMath::DegreesToRadians(kRaisedDegrees);
    for (int32 End = 0; End < 2; ++End)
    {
        const FVector Origin = End == 0 ? Source : Listener;
        for (int32 Ray = 0; Ray < kLevelRays + kRaisedRays; ++Ray)
        {
            const bool bLevel = Ray < kLevelRays;
            const float Turn = 2.f * PI * (bLevel ? static_cast<float>(Ray) / kLevelRays : (static_cast<float>(Ray - kLevelRays) + 0.5f) / kRaisedRays);
            const float Lift = bLevel ? 0.f : Raised;
            const FVector Direction(FMath::Cos(Turn) * FMath::Cos(Lift), FMath::Sin(Turn) * FMath::Cos(Lift), FMath::Sin(Lift));
            if (!Trace(Origin, Origin + Direction * kSurfaceReach, Hit)) continue;
            if (End == 0 && bLevel && Hit.Distance <= kRoomReach)
            {
                ++WallsNearSource;
                WallDistance += Hit.Distance;
            }
            const FVector Normal = Hit.ImpactNormal.GetSafeNormal();
            // What faces the sky is ground, already counted.
            if (Normal.Z > 0.7f) continue;
            if (Candidates.ContainsByPredicate([&](const FCandidate& Known) { return SamePlane(Known.Point, Known.Normal, Hit.ImpactPoint, Normal); })) continue;

            FVector Bounce;
            float Length = 0.f;
            if (!FNidalheimVoiceSpatializer::ReflectionPoint(Source, Listener, Hit.ImpactPoint, Normal, Bounce, Length)) continue;
            const float Direct = static_cast<float>(FVector::Dist(Source, Listener));
            if ((Length - Direct) / FNidalheimVoiceSpatializer::SpeedOfSound > FNidalheimVoiceSpatializer::MaxReflectionDelay) continue;
            // The wall must really be there where the voice would bounce, and both must see that spot.
            FHitResult There;
            if (!Trace(Bounce + Normal * 30., Bounce - Normal * 30., There) || FVector::DotProduct(There.ImpactNormal, Normal) < kSamePlaneCosine) continue;
            const FVector Spot = Bounce + Normal * 8.;
            if (!Clear(Source, Spot) || !Clear(Listener, Spot)) continue;
            Candidates.Add({ There.ImpactPoint, Normal, kWallReflectivity * FNidalheimVoiceSpatializer::LevelAt(Length, Range) });
        }
    }
    Candidates.Sort([](const FCandidate& A, const FCandidate& B) { return A.Score > B.Score; });

    // A wall keeps its slot from one look to the next, so its echo never jumps to another delay while it is heard.
    TArray<bool, TInlineAllocator<16>> Taken;
    Taken.Init(false, Candidates.Num());
    for (int32 Slot = 1; Slot < FNidalheimVoiceScene::MaxReflections; ++Slot)
    {
        FNidalheimVoiceSurface& Surface = Place.Surfaces[Slot];
        if (!Surface.bLive) continue;
        const int32 Same = Candidates.IndexOfByPredicate([&](const FCandidate& C) { return SamePlane(Surface.Point, Surface.Normal, C.Point, C.Normal); });
        if (Same != INDEX_NONE && Same < FNidalheimVoiceScene::MaxReflections - 1 && !Taken[Same])
        {
            Taken[Same] = true;
            Surface.Point = Candidates[Same].Point;
            Surface.Normal = Candidates[Same].Normal;
        }
        else
        {
            Surface.bLive = false;
            Surface.FreeAt = Now + kSurfaceRestSeconds;
        }
    }
    for (int32 Index = 0; Index < FMath::Min(Candidates.Num(), FNidalheimVoiceScene::MaxReflections - 1); ++Index)
    {
        if (Taken[Index]) continue;
        for (int32 Slot = 1; Slot < FNidalheimVoiceScene::MaxReflections; ++Slot)
        {
            FNidalheimVoiceSurface& Surface = Place.Surfaces[Slot];
            if (Surface.bLive || Now < Surface.FreeAt) continue;
            Surface.bLive = true;
            Surface.Point = Candidates[Index].Point;
            Surface.Normal = Candidates[Index].Normal;
            Surface.Reflectivity = kWallReflectivity;
            Surface.CutoffHz = kWallCutoffHz;
            break;
        }
    }

    // Under a roof and walled in on three sides at least: the place rings, the longer the larger it is. Anywhere else nothing does.
    const float Enclosed = bRoof && WallsNearSource * 4 >= kLevelRays * 3 ? static_cast<float>(WallsNearSource) / kLevelRays : 0.f;
    Place.RoomLevel = Enclosed * Enclosed * kRoomLevel;
    Place.RoomSeconds = WallsNearSource > 0 ? FMath::Clamp(0.15f + WallDistance / WallsNearSource / 100.f * 0.06f, 0.2f, 0.8f) : 0.4f;
}

static void NidalheimMiniaudioPlaybackCallback(ma_device* pDevice, void* pOutput, const void* /*pInput*/, ma_uint32 frameCount)
{
    if (!pDevice || !pOutput || frameCount == 0) return;
    auto* Context = static_cast<FNidalheimPlaybackContext*>(pDevice->pUserData);
    if (!Context || !Context->Buffer)
    {
        FMemory::Memzero(pOutput, SIZE_T(frameCount) * kOutputChannels * sizeof(int16));
        return;
    }

    // Render the mono voice into a fixed scratch block (no allocation on the audio thread), then
    // place it in the stereo field. Blocks are ~120 frames; the loop only guards bigger periods.
    constexpr ma_uint32 ScratchFrames = 1024;
    int16 Scratch[ScratchFrames];
    int16* Out = static_cast<int16*>(pOutput);
    const double Now = FPlatformTime::Seconds();
    for (ma_uint32 Done = 0; Done < frameCount;)
    {
        const ma_uint32 Count = FMath::Min(frameCount - Done, ScratchFrames);
        Context->Buffer->Render(Scratch, Count, Now);
        Context->Spatializer.MixToStereo(Scratch, Out + SIZE_T(Done) * kOutputChannels, Count, Context->Buffer->GetPlayingTag());
        Done += Count;
    }

    for (ma_uint32 Frame = 0; Frame < frameCount; ++Frame)
    {
        for (ma_uint32 Ear = 0; Ear < kOutputChannels; ++Ear)
        {
            const float Sample = static_cast<float>(Out[SIZE_T(Frame) * kOutputChannels + Ear]);
            Context->MeterSquares[Ear] += static_cast<double>(Sample) * Sample;
            Context->MeterPeak = FMath::Max(Context->MeterPeak, FMath::Abs(Sample));
        }
    }
    Context->MeterFrames += frameCount;
    if (Context->MeterFrames >= kMeterFrames)
    {
        for (ma_uint32 Ear = 0; Ear < kOutputChannels; ++Ear)
        {
            Context->HeardSquare[Ear].store(static_cast<float>(Context->MeterSquares[Ear] / Context->MeterFrames));
            Context->MeterSquares[Ear] = 0.;
        }
        Context->HeardPeak.store(Context->MeterPeak);
        Context->MeterPeak = 0.f;
        Context->MeterFrames = 0;
    }
    if (CVarNidalheimVoiceSilent.GetValueOnAnyThread() != 0)
    {
        FMemory::Memzero(pOutput, SIZE_T(frameCount) * kOutputChannels * sizeof(int16));
    }
}

void UNidalheimVoiceTurnPipelineComponent::EnsureMiniAudioPlaybackStarted()
{
    if (MiniAudioPlaybackDevice && SpeechPlaybackBuffer) return;

    // Make sure we don't leak a half-initialised state from a previous attempt.
    TearDownMiniAudioPlayback();

    SpeechPlaybackBuffer = new FNidalheimSpeechPlaybackBuffer();
    PlaybackContext = new FNidalheimPlaybackContext();
    PlaybackContext->Buffer = SpeechPlaybackBuffer;

    ma_device_config Config = ma_device_config_init(ma_device_type_playback);
    Config.playback.format = ma_format_s16;
    Config.playback.channels = kOutputChannels;
    Config.sampleRate = kPlaybackSampleRate;
    Config.dataCallback = &NidalheimMiniaudioPlaybackCallback;
    Config.pUserData = PlaybackContext;
    Config.performanceProfile = ma_performance_profile_low_latency;

    // 5 ms periods x 2 = ~10 ms playback-thread budget. WASAPI shared layer
    // typically adds ~10 ms on top, so total render latency lands ~20 ms (vs
    // 100-500 ms for USoundWaveProcedural + AudioMixer).
    Config.periodSizeInFrames = kPlaybackSampleRate / 200;
    Config.periods = 2;

    // Shared mode for playback so other apps (Discord, Windows alerts, etc.)
    // can still play sound through the speakers while the game is running.
    // Exclusive output would silence everything else, which is too disruptive
    // for a chat-with-an-agent use case.
    Config.playback.shareMode = ma_share_mode_shared;
    Config.wasapi.usage = ma_wasapi_usage_games;
    Config.wasapi.noAutoStreamRouting = MA_TRUE;
    Config.wasapi.noHardwareOffloading = MA_TRUE;

    void* DeviceMem = FMemory::Malloc(sizeof(ma_device));
    if (!DeviceMem)
    {
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio playback: device alloc failed"));
        TearDownMiniAudioPlayback();
        return;
    }
    ma_device* Device = static_cast<ma_device*>(DeviceMem);

    ma_device_id ChosenId;
    Config.playback.pDeviceID = ToDeviceId(GPlaybackDeviceId, ChosenId);
    ma_result InitResult = ma_device_init(NULL, &Config, Device);
    if (InitResult != MA_SUCCESS && Config.playback.pDeviceID)
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("miniaudio playback: chosen output unavailable (result=%d), falling back to the Windows default"),
            static_cast<int32>(InitResult));
        Config.playback.pDeviceID = nullptr;
        InitResult = ma_device_init(NULL, &Config, Device);
    }
    if (InitResult != MA_SUCCESS)
    {
        FMemory::Free(DeviceMem);
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio playback: ma_device_init failed"));
        TearDownMiniAudioPlayback();
        return;
    }

    if (ma_device_start(Device) != MA_SUCCESS)
    {
        ma_device_uninit(Device);
        FMemory::Free(DeviceMem);
        UE_LOG(LogNidalheimVoiceTurn, Error, TEXT("miniaudio playback: ma_device_start failed"));
        TearDownMiniAudioPlayback();
        return;
    }

    MiniAudioPlaybackDevice = DeviceMem;
    // The device is born at full volume: re-apply the player's voice setting immediately, otherwise
    // a device recreated mid-game would ignore the menu slider.
    ApplyVoicePlaybackVolume();
    UpdateSpatialization();
    if (UWorld* World = GetWorld())
    {
        World->GetTimerManager().SetTimer(SpeechStatsTimer, this, &UNidalheimVoiceTurnPipelineComponent::LogSpeechPlaybackStats, 1.0f, true);
        World->GetTimerManager().SetTimer(SpatialTimer, this, &UNidalheimVoiceTurnPipelineComponent::UpdateSpatialization, kSpatialUpdateSeconds, true);
    }
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("miniaudio playback started on '%s' (WASAPI shared, %u Hz mono PCM16 voice on a stereo device, period=%u frames)"),
        UTF8_TO_TCHAR(Device->playback.name), kPlaybackSampleRate, Config.periodSizeInFrames);
}

FString UNidalheimVoiceTurnPipelineComponent::GetPlayingSpeaker() const
{
    return SpeakerOfSpeech(SpeechPlaybackBuffer ? SpeechPlaybackBuffer->GetPlayingTag() : 0);
}

FString UNidalheimVoiceTurnPipelineComponent::SpeakerOfSpeech(const uint32 Tag) const
{
    for (int32 Index = SpeechSpeakers.Num() - 1; Tag != 0 && Index >= 0; --Index)
    {
        if (SpeechSpeakers[Index].Key == Tag) return SpeechSpeakers[Index].Value;
    }
    return FString();
}

void UNidalheimVoiceTurnPipelineComponent::UpdateSpatialization()
{
    if (!PlaybackContext) return;

    // The speech playing and the one waiting behind it: the second is ready before its first sample.
    const uint32 Playing = SpeechPlaybackBuffer ? SpeechPlaybackBuffer->GetPlayingTag() : 0;
    if (Playing != 0) LastPlayedSpeechTag = Playing;
    uint32 Waiting = 0;
    for (int32 Index = SpeechSpeakers.Num() - 1; Index >= 0 && SpeechSpeakers[Index].Key != LastPlayedSpeechTag; --Index)
    {
        Waiting = SpeechSpeakers[Index].Key;
    }
    const uint32 Tags[2] = { Playing != 0 ? Playing : Waiting, Playing != 0 ? Waiting : 0 };
    // Nothing is heard and nothing waits: no ray is cast for a silent voice.
    const bool bIdle = Playing == 0 && (!SpeechPlaybackBuffer || SpeechPlaybackBuffer->GetStats().QueuedFrames == 0);

    UWorld* World = GetWorld();
    APlayerController* Controller = World ? World->GetFirstPlayerController() : nullptr;
    if (!bSpatialize || !Controller)
    {
        PlaybackContext->Spatializer.SetScene(0, FNidalheimVoiceScene::Unplaced());
        for (const uint32 Tag : Tags)
        {
            if (Tag != 0) PlaybackContext->Spatializer.SetScene(Tag, FNidalheimVoiceScene::Unplaced());
        }
        return;
    }

    FNidalheimVoiceSpatializer::FListener Listener;
    FCollisionQueryParams Around;
    ListenerOf(*World, GetOwner(), Listener, Around);
    const FVector ListenerLocation = Listener.Location;
    const FNidalheimVoiceSpatializer::FRange Range{ SpatialReferenceDistance, SpatialMaxDistance, SpatialGroundLossFrom, SpatialGroundLossPerMeter,
        SpatialAirHighsAt30m };
    const double Now = World->GetTimeSeconds();

    for (const uint32 Tag : Tags)
    {
        if (Tag == 0 || bIdle) continue;
        FNidalheimVoiceSpatializer::FSource Source;
        bool bHasSource = false;
        if (SpeakerLocationProvider.IsBound()) bHasSource = SpeakerLocationProvider.Execute(SpeakerOfSpeech(Tag), Source.Location, Source.Facing);
        else if (SourceLocationProvider.IsBound()) bHasSource = Tag == Playing && SourceLocationProvider.Execute(Source.Location);
        else if (const AActor* Owner = GetOwner())
        {
            Source.Location = Owner->GetActorLocation();
            Source.Facing = Owner->GetActorForwardVector();
            bHasSource = true;
        }
        if (!bHasSource)
        {
            if (Tag == Playing || !SourceLocationProvider.IsBound()) PlaybackContext->Spatializer.SetScene(Tag, FNidalheimVoiceScene::Unplaced());
            continue;
        }

        FNidalheimVoicePlace* Place = PlaybackContext->Places[0].Tag == Tag ? &PlaybackContext->Places[0]
            : PlaybackContext->Places[1].Tag == Tag ? &PlaybackContext->Places[1] : nullptr;
        if (!Place)
        {
            Place = &PlaybackContext->Places[PlaybackContext->Places[0].Tag == Tags[0] || PlaybackContext->Places[0].Tag == Tags[1] ? 1 : 0];
            *Place = FNidalheimVoicePlace();
            Place->Tag = Tag;
        }

        if (Now - Place->TracedAt >= kSurfaceRefreshSeconds)
        {
            Place->TracedAt = Now;
            FCollisionQueryParams Params = Around;
            IgnoreBodiesAt(*World, Source.Location, Params);
            Place->ShadowGoal = bSpatialOcclusion ? MeasureShadow(*World, ListenerLocation, Source.Location, Params) : FNidalheimVoiceSpatializer::FShadow();
            if (bSpatialReflections)
            {
                TraceVoicePlace(*World, Source.Location, ListenerLocation, Range, Params, Now, *Place);
            }
            else
            {
                for (FNidalheimVoiceSurface& Surface : Place->Surfaces) Surface.bLive = false;
                Place->RoomLevel = 0.f;
            }
        }
        const float ShadowStep = Place->bFresh ? MAX_flt : kShadowDbPerSecond;
        Place->Shadow.Db = FMath::FInterpConstantTo(Place->Shadow.Db, Place->ShadowGoal.Db, kSpatialUpdateSeconds, ShadowStep);
        Place->Shadow.HighsDb = FMath::FInterpConstantTo(Place->Shadow.HighsDb, Place->ShadowGoal.HighsDb, kSpatialUpdateSeconds, ShadowStep);
        Place->bFresh = false;

        Place->Scene = ComposeVoiceScene(Source, Listener, Range, *Place);
        PlaybackContext->Spatializer.SetScene(Tag, Place->Scene);
    }
}

void UNidalheimVoiceTurnPipelineComponent::ProbeVoice(const FString& Speaker)
{
    const UWorld* World = GetWorld();
    FNidalheimVoiceSpatializer::FListener Listener;
    FCollisionQueryParams Params;
    FNidalheimVoiceSpatializer::FSource Source;
    if (!World || !ListenerOf(*World, GetOwner(), Listener, Params) || !SpeakerLocationProvider.IsBound()
        || !SpeakerLocationProvider.Execute(Speaker, Source.Location, Source.Facing))
    {
        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Voice of '%s': nowhere to place it"), *Speaker);
        return;
    }
    IgnoreBodiesAt(*World, Source.Location, Params);
    const FNidalheimVoiceSpatializer::FRange Range{ SpatialReferenceDistance, SpatialMaxDistance, SpatialGroundLossFrom, SpatialGroundLossPerMeter,
        SpatialAirHighsAt30m };
    FNidalheimVoicePlace Place;
    if (bSpatialOcclusion) Place.Shadow = MeasureShadow(*World, Listener.Location, Source.Location, Params);
    if (bSpatialReflections) TraceVoicePlace(*World, Source.Location, Listener.Location, Range, Params, World->GetTimeSeconds(), Place);
    Place.Scene = ComposeVoiceScene(Source, Listener, Range, Place);
    UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("Voice of '%s' would come from %.1f m:"), *Speaker, FVector::Dist(Source.Location, Listener.Location) / 100.);
    LogVoiceScene(Speaker, Place);
}

#if !UE_BUILD_SHIPPING
static FAutoConsoleCommandWithWorldAndArgs GNidalheimVoiceProbeCommand(
    TEXT("NidalheimVoice.Probe"),
    TEXT("NidalheimVoice.Probe <speaker> [speaker...] : log how each speaker's voice would reach the player right now, without playing anything."),
    FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Speakers, UWorld* World)
    {
        for (TObjectIterator<UNidalheimVoiceTurnPipelineComponent> It; It; ++It)
        {
            if (It->GetWorld() != World) continue;
            for (const FString& Speaker : Speakers) It->ProbeVoice(Speaker);
        }
    }));
#endif

void UNidalheimVoiceTurnPipelineComponent::SetVoicePlaybackVolume(float Volume)
{
    GVoicePlaybackVolume = FMath::Clamp(Volume, 0.f, 1.f);

    // Applies to pipelines already speaking. There are at most a handful (one per player), so the
    // iteration is negligible next to a slider drag.
    for (TObjectIterator<UNidalheimVoiceTurnPipelineComponent> It; It; ++It)
    {
        if (IsValid(*It))
        {
            It->ApplyVoicePlaybackVolume();
        }
    }
}

void UNidalheimVoiceTurnPipelineComponent::SetCaptureDevice(const FString& DeviceId)
{
    GCaptureDeviceId = DeviceId;
}

void UNidalheimVoiceTurnPipelineComponent::SetPlaybackDevice(const FString& DeviceId)
{
    if (DeviceId == GPlaybackDeviceId) return;
    GPlaybackDeviceId = DeviceId;
    for (TObjectIterator<UNidalheimVoiceTurnPipelineComponent> It; It; ++It)
    {
        if (It->MiniAudioPlaybackDevice) It->RestartPlayback();
    }
}

const FString& UNidalheimVoiceTurnPipelineComponent::GetPlaybackDevice()
{
    return GPlaybackDeviceId;
}

void UNidalheimVoiceTurnPipelineComponent::RestartPlayback()
{
    TearDownMiniAudioPlayback();
    EnsureMiniAudioPlaybackStarted();
    ResetSpeechPlayback();
}

void UNidalheimVoiceTurnPipelineComponent::ApplyVoicePlaybackVolume() const
{
    if (MiniAudioPlaybackDevice)
    {
        ma_device_set_master_volume(static_cast<ma_device*>(MiniAudioPlaybackDevice), GVoicePlaybackVolume);
    }
}

void UNidalheimVoiceTurnPipelineComponent::TearDownMiniAudioPlayback()
{
    if (UWorld* World = GetWorld())
    {
        World->GetTimerManager().ClearTimer(SpeechStatsTimer);
        World->GetTimerManager().ClearTimer(SpatialTimer);
    }
    if (MiniAudioPlaybackDevice)
    {
        ma_device* Device = static_cast<ma_device*>(MiniAudioPlaybackDevice);
        ma_device_stop(Device);
        ma_device_uninit(Device);
        FMemory::Free(MiniAudioPlaybackDevice);
        MiniAudioPlaybackDevice = nullptr;
    }
    // The device is stopped: neither the context nor the queue can be read any more.
    delete PlaybackContext;
    PlaybackContext = nullptr;
    delete SpeechPlaybackBuffer;
    SpeechPlaybackBuffer = nullptr;
    LastCompletedSpeechReplies = LastSpeechUnderruns = 0;
}

void UNidalheimVoiceTurnPipelineComponent::ResetSpeechPlayback()
{
    if (SpeechPlaybackBuffer) SpeechPlaybackBuffer->Reset();
    ActiveAudioRequestId.Reset();
    bRejectAudioReply = false;
}

void UNidalheimVoiceTurnPipelineComponent::LogSpeechPlaybackStats()
{
    if (!SpeechPlaybackBuffer) return;
    // Windows stops a device that is unplugged: move to the one it now uses by default, or voices stay silent.
    if (MiniAudioPlaybackDevice && ma_device_get_state(static_cast<ma_device*>(MiniAudioPlaybackDevice)) == ma_device_state_stopped)
    {
        UE_LOG(LogNidalheimVoiceTurn, Warning, TEXT("miniaudio playback: the output stopped, reopening"));
        RestartPlayback();
        return;
    }
    const uint32 Playing = SpeechPlaybackBuffer->GetPlayingTag();
    if (PlaybackContext && Playing != 0 && CVarNidalheimVoiceScene.GetValueOnGameThread() != 0)
    {
        for (const FNidalheimVoicePlace& Place : PlaybackContext->Places)
        {
            if (Place.Tag == Playing) LogVoiceScene(SpeakerOfSpeech(Playing), Place);
        }
        const auto Decibels = [](float Square) { return Square > 0.f ? 10.f * FMath::LogX(10.f, Square / (32768.f * 32768.f)) : -120.f; };
        const float Peak = PlaybackContext->HeardPeak.load();
        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("At the ears over the last half second: left %.1f dB, right %.1f dB, loudest sample %.1f dB (0 dB: full scale)"),
            Decibels(PlaybackContext->HeardSquare[0].load()), Decibels(PlaybackContext->HeardSquare[1].load()), Decibels(Peak * Peak));
    }
    const auto Stats = SpeechPlaybackBuffer->GetStats();
    if (Stats.CompletedReplies != LastCompletedSpeechReplies || Stats.Underruns != LastSpeechUnderruns)
    {
        UE_LOG(LogNidalheimVoiceTurn, Log, TEXT("TTS playback: received=%lld played=%lld queued=%lld cancelled=%lld frames; underruns=%lld rebuffer=%.0fms completed=%lld"),
            Stats.ReceivedFrames, Stats.PlayedFrames, Stats.QueuedFrames, Stats.CancelledFrames,
            Stats.Underruns, Stats.RebufferFrames * 1000.0 / kPlaybackSampleRate, Stats.CompletedReplies);
        LastCompletedSpeechReplies = Stats.CompletedReplies;
        LastSpeechUnderruns = Stats.Underruns;
    }
}
