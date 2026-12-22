import 'dart:async';

import 'package:flutter/services.dart';

import 'package:webrtc_interface/webrtc_interface.dart';

import '../encoded_relay.dart';
import 'rtc_peerconnection_impl.dart';
import 'rtc_rtp_receiver_impl.dart';
import 'utils.dart';

/// Forwards an already encoded H.264 or AV1 stream from an [RTCRtpReceiver] to
/// a local video source, without decoding or re-encoding it. An optional audio
/// receiver is relayed as-is as well: its Opus packets are carried through the
/// local audio source and re-sent without decoding or re-encoding.
///
/// The relay source can be used as a screen share source id:
/// `getDisplayMedia({'video': {'deviceId': {'exact': relay.displaySourceId}},
/// 'audio': true})`. Audio is returned only when the relay was created with an
/// `audioReceiver`.
///
/// Linux only for the PoC. The native side requires a patched libwebrtc build
/// (see third_party/libwebrtc).
class EncodedRelay {
  EncodedRelay._(this._id) {
    _eventSubscription = _eventChannelFor(_id)
        .receiveBroadcastStream()
        .listen(eventListener, onError: errorListener);
  }

  final String _id;
  final StreamController<EncodedRelayEvent> _events =
      StreamController<EncodedRelayEvent>.broadcast();
  StreamSubscription<dynamic>? _eventSubscription;
  bool _disposed = false;
  bool _previewEnabled = false;

  /// Whether the native build includes encoded relay support.
  static Future<bool> isSupported() async {
    if (!WebRTC.platformIsLinux) {
      return false;
    }
    try {
      final response = await WebRTC.invokeMethod<bool, dynamic>(
        'encodedRelayIsSupported',
      );
      return response ?? false;
    } on MissingPluginException {
      return false;
    } on PlatformException {
      return false;
    }
  }

  /// Creates a relay for [receiver].
  ///
  /// [audioReceiver] relays an Opus track from the same peer connection.
  ///
  /// [previewEnabled] additionally feeds the relayed video frames to the
  /// receiver's own decoder so its remote media track renders while the
  /// relay runs. See [setPreviewEnabled].
  ///
  /// Throws [UnsupportedError] when the native build does not include the
  /// feature.
  static Future<EncodedRelay> create(
    RTCPeerConnection pc,
    RTCRtpReceiver receiver, {
    RTCRtpReceiver? audioReceiver,
    bool previewEnabled = false,
  }) async {
    if (!await isSupported()) {
      throw UnsupportedError(
        'EncodedRelay is not supported by this build or platform',
      );
    }
    if (pc is! RTCPeerConnectionNative) {
      throw ArgumentError.value(pc, 'pc', 'must be a native peer connection');
    }
    if (receiver is! RTCRtpReceiverNative) {
      throw ArgumentError.value(
        receiver,
        'receiver',
        'must be a native receiver',
      );
    }
    if (receiver.peerConnectionId != pc.peerConnectionId) {
      throw ArgumentError(
        'receiver does not belong to the supplied peer connection',
      );
    }
    if (audioReceiver != null) {
      if (audioReceiver is! RTCRtpReceiverNative) {
        throw ArgumentError.value(
          audioReceiver,
          'audioReceiver',
          'must be a native receiver',
        );
      }
      if (audioReceiver.peerConnectionId != pc.peerConnectionId) {
        throw ArgumentError(
          'audioReceiver does not belong to the supplied peer connection',
        );
      }
    }

    try {
      final response = await WebRTC.invokeMethod(
        'createEncodedRelay',
        <String, dynamic>{
          'peerConnectionId': pc.peerConnectionId,
          'receiverId': receiver.receiverId,
          if (audioReceiver != null)
            'audioReceiverId': audioReceiver.receiverId,
          'previewEnabled': previewEnabled,
        },
      );
      final relayId = response['relayId'];
      if (relayId is! String || relayId.isEmpty) {
        throw StateError('createEncodedRelay returned no relayId');
      }
      final relay = EncodedRelay._(relayId);
      relay._previewEnabled = previewEnabled;
      return relay;
    } on PlatformException catch (e) {
      throw 'Unable to EncodedRelay::create: ${e.message}';
    }
  }

  /// Native relay id.
  String get id => _id;

  /// Source id to pass to `getDisplayMedia` to create a local track fed by
  /// this relay.
  String get displaySourceId => 'whip-relay:$_id';

  /// Relay lifecycle events.
  Stream<EncodedRelayEvent> get events => _events.stream;

  /// Current counters and resolution.
  Future<EncodedRelayStats> getStats() async {
    try {
      final response = await WebRTC.invokeMethod(
        'encodedRelayGetStats',
        <String, dynamic>{'relayId': _id},
      );
      return EncodedRelayStats(
        frames: _asInt(response['frames']),
        keyFrames: _asInt(response['keyFrames']),
        dropped: _asInt(response['dropped']),
        width: _asInt(response['width']),
        height: _asInt(response['height']),
        codec: _asString(response['codec']),
        audioPackets: _asInt(response['audioPackets']),
        audioDropped: _asInt(response['audioDropped']),
      );
    } on PlatformException catch (e) {
      throw 'Unable to EncodedRelay::getStats: ${e.message}';
    }
  }

  /// Asks the sender for a key frame. The current OBS WHIP output ignores
  /// PLI, so this is best effort.
  Future<void> requestKeyFrame() async {
    try {
      await WebRTC.invokeMethod(
        'encodedRelayRequestKeyFrame',
        <String, dynamic>{'relayId': _id},
      );
    } on PlatformException catch (e) {
      throw 'Unable to EncodedRelay::requestKeyFrame: ${e.message}';
    }
  }

  /// Whether the receiver also decodes the relayed video frames (diagnostic
  /// copy of the last [setPreviewEnabled] state).
  bool get previewEnabled => _previewEnabled;

  /// Turns decoding of the relayed video frames on and off for the
  /// receiver's own remote media track, so an `RTCVideoRenderer` can show
  /// what the relay is forwarding without pausing the relay itself.
  ///
  /// Decoding costs CPU for every frame while it is on: enable it only
  /// while a preview widget is really visible, and turn it off otherwise.
  /// Turning it off stops the decoder but does not destroy it; turning it
  /// on again requests a key frame, and frames before the next key frame
  /// can be missing or garbled. OBS ignores PLI and emits a key frame
  /// every one to two seconds, so the first preview frame can take a
  /// moment.
  ///
  /// The switch belongs to the receiver: two relays on one receiver are
  /// not supported and the last call wins.
  Future<void> setPreviewEnabled(bool enabled) async {
    try {
      await WebRTC.invokeMethod(
        'encodedRelaySetPreviewEnabled',
        <String, dynamic>{'relayId': _id, 'enabled': enabled},
      );
      _previewEnabled = enabled;
    } on PlatformException catch (e) {
      throw 'Unable to EncodedRelay::setPreviewEnabled: ${e.message}';
    }
  }

  /// Stops forwarding and ends the local tracks created from this relay.
  Future<void> dispose() async {
    if (_disposed) {
      return;
    }
    _disposed = true;

    await _eventSubscription?.cancel();
    _eventSubscription = null;
    await _events.close();

    try {
      await WebRTC.invokeMethod('disposeEncodedRelay', <String, dynamic>{
        'relayId': _id,
      });
    } on PlatformException catch (e) {
      throw 'Unable to EncodedRelay::dispose: ${e.message}';
    }
  }

  EventChannel _eventChannelFor(String relayId) {
    return EventChannel('FlutterWebRTC/encodedRelayEvent$relayId');
  }

  void errorListener(Object obj) {
    if (obj is Exception) {
      throw obj;
    }
  }

  /// Parses one native event. Public so unit tests can drive it directly.
  void eventListener(dynamic event) {
    if (_disposed) {
      return;
    }
    final Map<dynamic, dynamic> map = event;
    switch (map['event']) {
      case 'firstKeyFrame':
        _events.add(EncodedRelayFirstKeyFrame(codec: _asString(map['codec'])));
        break;
      case 'resolutionChanged':
        _events.add(
          EncodedRelayResolutionChanged(
            _asInt(map['width']),
            _asInt(map['height']),
          ),
        );
        break;
      case 'ended':
        _events.add(const EncodedRelayEnded());
        break;
    }
  }

  static String _asString(dynamic value) {
    if (value is String) {
      return value;
    }
    return '';
  }

  static int _asInt(dynamic value) {
    if (value is int) {
      return value;
    }
    if (value is num) {
      return value.toInt();
    }
    return 0;
  }
}
