import 'dart:async';

import 'package:flutter/material.dart';
import 'package:flutter_webrtc/flutter_webrtc.dart';

/// Encoded relay loopback without OBS or sardry.
///
/// PC1 sends a screen capture encoded as H.264, together with the system audio
/// encoded as Opus. PC2 receives both, and its receivers feed an [EncodedRelay]
/// (see [EncodedRelay.create]). The relay sources are used as a local screen
/// share on PC3, which sends them to PC4. Neither the frames nor the audio
/// packets are decoded or re-encoded on the relay path.
///
/// The middle tile renders PC2's remote track: the switch turns
/// [EncodedRelay.setPreviewEnabled] on, so the relay keeps forwarding while
/// the receiver's own decoder renders the same stream.
class EncodedRelayLoopbackSample extends StatefulWidget {
  static const String tag = 'encoded_relay_loopback_sample';

  @override
  State<EncodedRelayLoopbackSample> createState() =>
      _EncodedRelayLoopbackSampleState();
}

class _EncodedRelayLoopbackSampleState
    extends State<EncodedRelayLoopbackSample> {
  final RTCVideoRenderer _sourceRenderer = RTCVideoRenderer();
  final RTCVideoRenderer _previewRenderer = RTCVideoRenderer();
  final RTCVideoRenderer _outputRenderer = RTCVideoRenderer();

  RTCPeerConnection? _pc1;
  RTCPeerConnection? _pc2;
  RTCPeerConnection? _pc3;
  RTCPeerConnection? _pc4;

  MediaStream? _captureStream;
  MediaStream? _relayStream;
  MediaStream? _pc2Stream;
  String? _pc2TrackId;
  EncodedRelay? _relay;
  RTCRtpReceiver? _pc2AudioReceiver;
  StreamSubscription<EncodedRelayEvent>? _relayEvents;
  Timer? _statsTimer;

  String _status = 'Idle';
  bool _running = false;
  bool _stopping = false;
  bool _relayCreated = false;
  bool _previewOn = false;

  static const Map<String, dynamic> _configuration = <String, dynamic>{
    'iceServers': <dynamic>[],
    'sdpSemantics': 'unified-plan',
  };

  static const Map<String, dynamic> _constraints = <String, dynamic>{
    'mandatory': <String, dynamic>{},
    'optional': <dynamic>[],
  };

  @override
  void initState() {
    super.initState();
    _initRenderers();
  }

  @override
  void deactivate() {
    _stop();
    super.deactivate();
  }

  @override
  void dispose() {
    _stop();
    _sourceRenderer.dispose();
    _previewRenderer.dispose();
    _outputRenderer.dispose();
    super.dispose();
  }

  Future<void> _initRenderers() async {
    await _sourceRenderer.initialize();
    await _previewRenderer.initialize();
    await _outputRenderer.initialize();
  }

  Future<RTCPeerConnection> _newPeerConnection() async {
    final pc = await createPeerConnection(_configuration, _constraints);
    pc.onIceConnectionState = (state) {
      _setStatus('ICE: $state');
    };
    return pc;
  }

  void _setStatus(String status) {
    if (!mounted) {
      return;
    }
    setState(() {
      _status = status;
    });
  }

  Future<void> _start() async {
    if (_running) {
      return;
    }
    if (!await EncodedRelay.isSupported()) {
      _setStatus(
        'EncodedRelay is not supported by this platform or libwebrtc build.',
      );
      return;
    }

    _running = true;
    _relayCreated = false;
    _pc2AudioReceiver = null;
    _pc2Stream = null;
    _pc2TrackId = null;
    _setStatus('Creating peer connections...');

    try {
      _pc1 = await _newPeerConnection();
      _pc2 = await _newPeerConnection();
      _pc3 = await _newPeerConnection();
      _pc4 = await _newPeerConnection();

      _pc2!.onTrack = _onPc2Track;
      _pc4!.onTrack = _onPc4Track;

      _setStatus('Capturing the screen...');
      final capture = await navigator.mediaDevices.getDisplayMedia(
        <String, dynamic>{'video': true, 'audio': true},
      );
      _captureStream = capture;
      final sourceTrack = capture.getVideoTracks().first;
      sourceTrack.onEnded = () {
        _setStatus('Screen capture ended.');
        _stop();
      };
      _sourceRenderer.srcObject = capture;

      await _pc1!.addTrack(sourceTrack, capture);
      await _preferH264(_pc1!, sourceTrack.id);
      final audioTracks = capture.getAudioTracks();
      if (audioTracks.isNotEmpty) {
        await _pc1!.addTrack(audioTracks.first, capture);
      }

      _setStatus('Connecting PC1 to PC2...');
      await _connect(_pc1!, _pc2!);
      _setStatus('Waiting for the first key frame...');
    } catch (e) {
      _setStatus('Failed to start: $e');
      await _stop();
    }
  }

  Future<void> _onPc2Track(RTCTrackEvent event) async {
    final receiver = event.receiver;
    if (receiver == null) {
      return;
    }
    if (event.track.kind == 'audio') {
      _pc2AudioReceiver = receiver;
      return;
    }
    if (event.track.kind != 'video' || _relayCreated) {
      return;
    }
    _relayCreated = true;
    // Keep the remote track of the receiver the relay takes over: with
    // preview decoding the same track renders the relayed stream.
    _pc2Stream = event.streams.isNotEmpty ? event.streams.first : null;
    _pc2TrackId = event.track.id;

    // The relay fixes its audio receiver when it is created, so give the audio
    // track of the same offer a moment to arrive.
    await Future<void>.delayed(const Duration(milliseconds: 300));

    try {
      _setStatus('Creating the encoded relay...');
      final relay = await EncodedRelay.create(
        _pc2!,
        receiver,
        audioReceiver: _pc2AudioReceiver,
      );
      _relay = relay;
      _relayEvents = relay.events.listen(_onRelayEvent);
      if (_previewOn) {
        await _attachPreview();
      }

      _statsTimer?.cancel();
      _statsTimer = Timer.periodic(const Duration(seconds: 1), (_) async {
        await _refreshStats();
      });

      _setStatus('Creating the relay tracks...');
      final relayStream = await navigator.mediaDevices.getDisplayMedia(
        <String, dynamic>{
          'video': <String, dynamic>{
            'deviceId': <String, dynamic>{'exact': relay.displaySourceId},
          },
          'audio': true,
        },
      );
      _relayStream = relayStream;
      final relayTrack = relayStream.getVideoTracks().first;
      relayTrack.onEnded = () {
        _setStatus('The relay ended.');
        _stop();
      };

      await _pc3!.addTrack(relayTrack, relayStream);
      await _preferH264(_pc3!, relayTrack.id);
      final relayAudioTracks = relayStream.getAudioTracks();
      if (relayAudioTracks.isNotEmpty) {
        await _pc3!.addTrack(relayAudioTracks.first, relayStream);
      }

      _setStatus('Connecting the relay to PC4...');
      await _connect(_pc3!, _pc4!);
    } catch (e) {
      _setStatus('Failed to create the relay: $e');
      await _stop();
    }
  }

  void _onPc4Track(RTCTrackEvent event) {
    if (event.track.kind != 'video') {
      return;
    }
    _outputRenderer.srcObject =
        event.streams.isNotEmpty ? event.streams.first : null;
    _setStatus('Relay stream is playing on PC4.');
  }

  /// Renders the remote track of the receiver the relay reads, and turns
  /// relay preview decoding on. Decoding costs CPU for every frame, so a
  /// real application keeps it on only while the preview widget is visible.
  Future<void> _attachPreview() async {
    final relay = _relay;
    final trackId = _pc2TrackId;
    if (relay == null || trackId == null) {
      return;
    }
    final stream = _pc2Stream;
    if (stream != null) {
      _previewRenderer.srcObject = stream;
    } else {
      // Offers without msid leave event.streams empty: render the track
      // by id.
      await _previewRenderer.setSrcObject(stream: null, trackId: trackId);
    }
    try {
      await relay.setPreviewEnabled(true);
    } catch (e) {
      _setStatus('Failed to enable the preview: $e');
    }
  }

  Future<void> _detachPreview() async {
    _previewRenderer.srcObject = null;
    final relay = _relay;
    if (relay == null) {
      return;
    }
    try {
      await relay.setPreviewEnabled(false);
    } catch (e) {
      _setStatus('Failed to disable the preview: $e');
    }
  }

  Future<void> _onPreviewToggled(bool value) async {
    setState(() {
      _previewOn = value;
    });
    if (value) {
      await _attachPreview();
    } else {
      await _detachPreview();
    }
  }

  void _onRelayEvent(EncodedRelayEvent event) {
    if (event is EncodedRelayFirstKeyFrame) {
      _setStatus('First key frame received.');
    } else if (event is EncodedRelayResolutionChanged) {
      _setStatus('Relay resolution: ${event.width}x${event.height}');
    } else if (event is EncodedRelayEnded) {
      _setStatus('The relay ended.');
      _stop();
    }
  }

  Future<void> _refreshStats() async {
    final relay = _relay;
    if (relay == null) {
      return;
    }
    try {
      final stats = await relay.getStats();
      _setStatus(
        'Relay: ${stats.codec} ${stats.width}x${stats.height}, '
        '${stats.frames} frames, ${stats.keyFrames} key, '
        '${stats.dropped} dropped, ${stats.audioPackets} audio packets '
        '(${stats.audioDropped} dropped)',
      );
    } catch (e) {
      _setStatus('getStats failed: $e');
    }
  }

  Future<void> _preferH264(RTCPeerConnection pc, String? trackId) async {
    final caps = await getRtpSenderCapabilities('video');
    final h264 = caps.codecs
            ?.where((codec) => codec.mimeType.toLowerCase().contains('h264'))
            .toList() ??
        <RTCRtpCodecCapability>[];
    if (h264.isEmpty) {
      _setStatus('H.264 is not available in the sender capabilities.');
      return;
    }
    for (final transceiver in await pc.getTransceivers()) {
      if (transceiver.sender.track?.id == trackId) {
        await transceiver.setCodecPreferences(h264);
      }
    }
  }

  Future<void> _connect(RTCPeerConnection a, RTCPeerConnection b) async {
    final offer = await a.createOffer();
    await a.setLocalDescription(offer);
    await _waitForIce(a);
    final local = await a.getLocalDescription();
    await b.setRemoteDescription(local!);

    final answer = await b.createAnswer();
    await b.setLocalDescription(answer);
    await _waitForIce(b);
    final remote = await b.getLocalDescription();
    await a.setRemoteDescription(remote!);
  }

  /// Offer/answer without trickle ICE, so wait until host candidates are in
  /// the description. The timeout keeps a failed gathering from hanging the
  /// page.
  Future<void> _waitForIce(RTCPeerConnection pc) async {
    if (pc.iceGatheringState ==
        RTCIceGatheringState.RTCIceGatheringStateComplete) {
      return;
    }
    final completer = Completer<void>();
    void listener(RTCIceGatheringState state) {
      if (state == RTCIceGatheringState.RTCIceGatheringStateComplete &&
          !completer.isCompleted) {
        completer.complete();
      }
    }

    pc.onIceGatheringState = listener;
    final timer = Timer(const Duration(seconds: 2), () {
      if (!completer.isCompleted) {
        completer.complete();
      }
    });
    await completer.future;
    timer.cancel();
    pc.onIceGatheringState = null;
  }

  Future<void> _stop() async {
    if (_stopping) {
      return;
    }
    _stopping = true;
    _statsTimer?.cancel();
    _statsTimer = null;

    await _relayEvents?.cancel();
    _relayEvents = null;
    await _relay?.dispose();
    _relay = null;

    _sourceRenderer.srcObject = null;
    _previewRenderer.srcObject = null;
    _outputRenderer.srcObject = null;

    await _relayStream?.dispose();
    _relayStream = null;
    await _captureStream?.dispose();
    _captureStream = null;

    for (final pc in <RTCPeerConnection?>[_pc1, _pc2, _pc3, _pc4]) {
      if (pc == null) {
        continue;
      }
      try {
        await pc.close();
        await pc.dispose();
      } catch (e) {
        print('peer connection teardown failed: $e');
      }
    }
    _pc1 = null;
    _pc2 = null;
    _pc3 = null;
    _pc4 = null;

    _running = false;
    _relayCreated = false;
    _stopping = false;
    _setStatus('Stopped.');
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('Encoded Relay Loopback')),
      body: Column(
        children: <Widget>[
          Padding(padding: const EdgeInsets.all(8), child: Text(_status)),
          Expanded(
            child: Row(
              children: <Widget>[
                Expanded(
                  child: Column(
                    children: <Widget>[
                      const Text('PC1 source'),
                      Expanded(child: RTCVideoView(_sourceRenderer)),
                    ],
                  ),
                ),
                Expanded(
                  child: Column(
                    children: <Widget>[
                      Row(
                        mainAxisAlignment: MainAxisAlignment.center,
                        children: <Widget>[
                          const Text('PC2 preview'),
                          Switch(
                            value: _previewOn,
                            onChanged: _onPreviewToggled,
                          ),
                        ],
                      ),
                      Expanded(child: RTCVideoView(_previewRenderer)),
                    ],
                  ),
                ),
                Expanded(
                  child: Column(
                    children: <Widget>[
                      const Text('PC4 relay output'),
                      Expanded(child: RTCVideoView(_outputRenderer)),
                    ],
                  ),
                ),
              ],
            ),
          ),
        ],
      ),
      floatingActionButton: FloatingActionButton(
        onPressed: _running ? _stop : _start,
        tooltip: _running ? 'Stop' : 'Start',
        child: Icon(_running ? Icons.stop : Icons.play_arrow),
      ),
    );
  }
}
