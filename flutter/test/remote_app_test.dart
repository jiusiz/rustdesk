import 'dart:async';

import 'package:flutter/material.dart';
import 'package:flutter_hbb/common.dart';
import 'package:flutter_hbb/common/widgets/peer_card.dart';
import 'package:flutter_hbb/generated_bridge.dart';
import 'package:flutter_hbb/models/peer_model.dart';
import 'package:flutter_hbb/models/peer_tab_model.dart';
import 'package:flutter_hbb/models/platform_model.dart';
import 'package:flutter_test/flutter_test.dart' hide isWindows, isMacOS;

class _Binding extends Fake implements RustdeskImpl {
  final events = StreamController<EventToUI>.broadcast();
  final starts = <SessionID>[];
  final logins = <SessionID>[];
  final closes = <SessionID>[];
  final refreshes = <SessionID>[];
  bool supported = true;
  String method = '';

  @override
  String translate(
          {required String name, required String locale, dynamic hint}) =>
      name;

  @override
  Future<String> mainHandleRelayId({required String id, dynamic hint}) async =>
      id;

  @override
  String sessionAddSync(
      {required SessionID sessionId,
      required String id,
      required bool isFileTransfer,
      required bool isViewCamera,
      required bool isPortForward,
      required bool isRdp,
      required bool isTerminal,
      required String switchUuid,
      required bool forceRelay,
      required String password,
      required bool isSharedPassword,
      String? connToken,
      required String loginMethod,
      dynamic hint}) {
    method = loginMethod;
    return '';
  }

  @override
  String? sessionGetCommonSync(
          {required SessionID sessionId,
          required String key,
          required String param,
          dynamic hint}) =>
      supported && key == 'login_method' ? method : '';

  @override
  Stream<EventToUI> sessionStart(
      {required SessionID sessionId, required String id, dynamic hint}) {
    starts.add(sessionId);
    return events.stream;
  }

  @override
  Future<bool?> sessionGetRemember(
          {required SessionID sessionId, dynamic hint}) async =>
      false;

  @override
  Future<void> sessionLogin(
          {required SessionID sessionId,
          required String osUsername,
          required String osPassword,
          required String password,
          required bool remember,
          dynamic hint}) async =>
      logins.add(sessionId);

  @override
  bool sessionGetEnableTrustedDevices(
          {required SessionID sessionId, dynamic hint}) =>
      false;

  @override
  Future<void> sessionSend2Fa(
          {required SessionID sessionId,
          required String code,
          required bool trustThisDevice,
          dynamic hint}) async =>
      logins.add(sessionId);

  @override
  Future<void> sessionToggleOption(
      {required SessionID sessionId,
      required String value,
      dynamic hint}) async {
    if (value == 'remote_app') refreshes.add(sessionId);
  }

  @override
  Future<void> sessionClose(
          {required SessionID sessionId, dynamic hint}) async =>
      closes.add(sessionId);
}

void main() {
  test('device cards offer remote apps for same and cross-platform peers', () {
    bool offersApps(String platform) => RecentPeerCard(
            peer: Peer.fromJson({'id': '123456', 'platform': platform}))
        .canOfferRemoteApps;

    for (final platform in ['Windows', 'Mac OS', '']) {
      expect(offersApps(platform), isWindows || isMacOS, reason: platform);
    }
    expect(offersApps('Linux'), isFalse);
  });

  for (final platform in ['Mac OS', 'Windows', 'unknown']) {
    final supported = platform != 'unknown';
    testWidgets(
        supported
            ? 'device menu reuses the $platform app session without a desktop image'
            : 'an older core cannot start a desktop for a remote app request',
        (tester) async {
      isTest = true;
      final api = _Binding()..supported = supported;
      platformFFI.setBindingForTesting(api);
      addTearDown(api.events.close);
      await tester.pumpWidget(
          MaterialApp(navigatorKey: globalKey, home: const Scaffold()));
      final peer = Peer.fromJson({'id': '123456', 'platform': platform});
      void open() => connectInPeerTab(
          tester.element(find.byType(Scaffold)), peer, PeerTabIndex.recent,
          remoteApp: true, loginMethod: supported ? '' : 'request-approval');
      open();
      await tester.pump();
      await tester.pump();
      if (!supported) {
        expect(api.method, 'remote-app-approval');
        expect(api.starts, isEmpty);
        expect(api.closes, hasLength(1));
        expect(find.text('Remote apps are unavailable'), findsOneWidget);
        await tester.tap(find.text('OK'));
      } else {
        expect(api.method, 'remote-app');
        expect(find.text('Connecting...'), findsOneWidget);
        for (final type in ['input-password', 'input-2fa']) {
          api.events.add(EventToUI.event(
              '{"name":"msgbox","type":"$type","title":"Login","text":""}'));
          await tester.pumpAndSettle();
          await tester.enterText(find.byType(TextField), '123456');
          await tester.tap(find.text('OK'));
          await tester.pump();
        }
        expect(api.logins, [api.starts.single, api.starts.single]);
        api.events
            .add(const EventToUI.event('{"name":"peer_info","displays":"[]"}'));
        await tester.pumpAndSettle();
        expect(find.byType(AlertDialog), findsNothing);
        open();
        await tester.pump();
        expect(api.refreshes, [api.starts.single]);
        api.events.add(const EventToUI.event('{"name":"close_connection"}'));
        await tester.pump();
        expect(api.closes, [api.starts.single]);
      }
      await tester.pumpAndSettle();
    });
  }
}
