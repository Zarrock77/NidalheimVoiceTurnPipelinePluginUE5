# Changelog

All notable changes to this plugin are documented here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project
adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added
- Pick the microphone and the output device (`NidalheimVoiceDevices`, `SetCaptureDevice`, `SetPlaybackDevice`), with
  a fallback to the Windows default when the device is missing or unplugged.
- The 3D voice uses measured head filters (MIT KEMAR data, see `ThirdParty/KEMAR/README.md`), reflections under a
  roof and muffling behind obstacles.

### Changed
- `SpatialMinDistance` and `SpatialRolloff` are replaced by `SpatialReferenceDistance` and the `SpatialGroundLoss*`
  properties.

## [0.2.1] - 2026-10-23

### Added
- Plugin icon (`Resources/Icon128.png`) and install steps for Fab in the README.

### Changed
- The four team members are named as copyright holders in `LICENSE` and in the `.uplugin` `CreatedBy`.

## [0.2.0] - 2026-10-15

### Added
- 3D voice (`bSpatialize`, `SpatialMinDistance`, `SpatialMaxDistance`, `SpatialRolloff`): distance
  attenuation and left/right balance inside the miniaudio playback path, with no added latency.
  `SourceLocationProvider` tells the plugin where the speaker is when the owning actor is not its body.
  Off by default.

### Changed
- The playback device is now stereo (the TTS stream is still 24 kHz mono). A centered voice is exactly as
  loud as before.

## [0.1.0] - 2026-10-01

First public release (beta), extracted from Nidalheim's `ANidalheimNPCCharacter`.
Requires Unreal Engine 5.8, Windows (Win64) only.

### Added
- `UNidalheimVoiceTurnPipelineComponent`: text and audio WebSocket channels, push-to-talk
  capture and low-latency TTS playback (miniaudio, WASAPI), reconnection of the text channel.
- Pluggable authentication through a token provider delegate: no dependency on a specific
  auth system.
- `OnMessageReceived`, `OnUserTranscription`, `OnTextChannelConnected` and
  `OnUnhandledServerEvent` delegates so the host game handles its own server events.
- Automation tests (`NidalheimVoiceTurnPipeline.*`): URL building, typed-event routing,
  token provider behavior, playback jitter buffer.
- Open-source hygiene: MIT license, CONTRIBUTING, CODE_OF_CONDUCT, SECURITY, issue and PR
  templates, gitleaks secret scanning, strict `main` branch protection.

### Known limitations
- TTS playback is fixed at 24 kHz mono; only the capture sample rate is configurable.
- Windows only (miniaudio is built with WASAPI only).
- Pairs with the Node.js backend package `nidalheim-voice-turn-pipeline`; a real
  end-to-end voice round-trip still has to be validated in a host project.

[0.2.1]: https://github.com/Zarrock77/NidalheimVoiceTurnPipelinePluginUE5/releases/tag/v0.2.1
[0.2.0]: https://github.com/Zarrock77/NidalheimVoiceTurnPipelinePluginUE5/releases/tag/v0.2.0
[0.1.0]: https://github.com/Zarrock77/NidalheimVoiceTurnPipelinePluginUE5/releases/tag/v0.1.0
