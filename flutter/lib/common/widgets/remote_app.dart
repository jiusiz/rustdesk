import 'dart:async';
import 'dart:convert';

import 'package:flutter/material.dart';
import 'package:uuid/uuid.dart';

import '../../common.dart';
import '../../generated_bridge.dart'
    if (dart.library.html) '../../web/bridge.dart';
import '../../models/platform_model.dart';

/// A device-list connection has no desktop tab, canvas or display texture.
class RemoteAppSession {
  static final _sessions = <String, RemoteAppSession>{};

  final String id;
  final _session = const Uuid().v4obj();
  final _dialogs = OverlayDialogManager();
  StreamSubscription<EventToUI>? _events;
  bool _added = false;
  bool _ready = false;

  RemoteAppSession._(this.id);

  static Future<void> connect(String peerId,
      {required String password,
      required bool shared,
      required bool approval}) async {
    final raw = peerId.replaceAll(' ', '');
    final id = await bind.mainHandleRelayId(id: raw);
    if (id.isEmpty) return;
    final existing = _sessions[id];
    if (existing != null) {
      if (existing._ready) {
        await bind.sessionToggleOption(
            sessionId: existing._session, value: 'remote_app');
      }
      return;
    }
    final session = RemoteAppSession._(id);
    _sessions[id] = session;
    try {
      session._start(password, shared, approval, raw != id);
    } catch (_) {
      session._close('Remote apps are unavailable');
    }
  }

  void _start(String password, bool shared, bool approval, bool relay) {
    final method = approval ? 'remote-app-approval' : 'remote-app';
    final error = bind.sessionAddSync(
        sessionId: _session,
        id: id,
        isFileTransfer: false,
        isViewCamera: false,
        isPortForward: false,
        isRdp: false,
        isTerminal: false,
        switchUuid: '',
        forceRelay: relay,
        password: password,
        isSharedPassword: shared,
        connToken: null,
        loginMethod: method);
    _added = error.isEmpty;
    // An older local Rust library can silently ignore an unknown login method.
    if (!_added ||
        bind.sessionGetCommonSync(
                sessionId: _session, key: 'login_method', param: '') !=
            method) {
      _close('Remote apps are unavailable');
      return;
    }
    _waiting('Connecting...');
    _events = bind.sessionStart(sessionId: _session, id: id).listen(_event,
        onDone: _close, onError: (Object _) => _close('Connection Error'));
  }

  void _waiting(String text) {
    _dialogs.dismissAll();
    _dialogs.showLoading(text, onCancel: _close, tag: '$_session-wait');
  }

  void _event(EventToUI event) {
    if (event is! EventToUI_Event || _sessions[id] != this) return;
    if (event.field0 == 'close') return _close();
    final data = jsonDecode(event.field0) as Map<String, dynamic>;
    switch (data['name']) {
      case 'close_connection':
        _close();
        break;
      case 'peer_info':
        _ready = true;
        _dialogs.dismissAll();
        break;
      case 'msgbox':
        final type = data['type'] as String;
        final title = data['title'] as String;
        final text = data['text'] as String;
        if (type == 'input-password' ||
            type == 're-input-password' ||
            type == 'input-2fa') {
          _credentials(title, type == 'input-2fa');
        } else if (type == 'wait-remote-accept-nook') {
          _waiting(text);
        } else if (type.contains('insecure-connection')) {
          _dialogs.dismissAll();
          _dialogs.show(
              (setState, close, context) => CustomAlertDialog(
                    title: Text(translate(title)),
                    content: Text(translate(text)),
                    onCancel: _close,
                    onSubmit: _close,
                    actions: [
                      dialogButton('Disconnect', onPressed: _close),
                      dialogButton('Continue', isOutline: true, onPressed: () {
                        _waiting('Connecting...');
                        bind.sessionSetCommon(
                            sessionId: _session,
                            key: 'continue-insecure-connection',
                            value: 'Y');
                      }),
                    ],
                  ),
              tag: '$_session-confirm');
        } else if (type != 'success') {
          _close(text.isEmpty ? title : text);
        }
        break;
    }
  }

  Future<void> _credentials(String title, bool otp) async {
    _dialogs.dismissAll();
    var remember =
        !otp && (await bind.sessionGetRemember(sessionId: _session) ?? false);
    if (_sessions[id] != this || _ready) return;
    final canRemember =
        !otp || bind.sessionGetEnableTrustedDevices(sessionId: _session);
    var value = '';
    void submit() {
      if (value.isEmpty) return;
      _waiting('Logging in...');
      if (otp) {
        bind.sessionSend2Fa(
            sessionId: _session, code: value.trim(), trustThisDevice: remember);
      } else {
        bind.sessionLogin(
            sessionId: _session,
            osUsername: '',
            osPassword: '',
            password: value,
            remember: remember);
      }
    }

    _dialogs.show(
        (setState, close, context) => CustomAlertDialog(
              title: Text('${translate("Remote apps")} · $id'),
              content: Column(
                  mainAxisSize: MainAxisSize.min,
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    Text(translate(title)),
                    TextField(
                        autofocus: true,
                        obscureText: !otp,
                        autocorrect: false,
                        enableSuggestions: false,
                        onChanged: (s) => value = s,
                        decoration: InputDecoration(
                            labelText: translate(
                                otp ? 'Verification code' : 'Password'))),
                    if (canRemember)
                      CheckboxListTile(
                          contentPadding: EdgeInsets.zero,
                          dense: true,
                          controlAffinity: ListTileControlAffinity.leading,
                          title: Text(translate(
                              otp ? 'Trust this device' : 'Remember password')),
                          value: remember,
                          onChanged: (v) =>
                              setState(() => remember = v ?? false)),
                  ]),
              actions: [
                dialogButton('Cancel', onPressed: _close, isOutline: true),
                dialogButton('OK', onPressed: submit),
              ],
              onSubmit: submit,
              onCancel: _close,
            ),
        tag: '$_session-auth');
  }

  void _close([String? error]) {
    if (_sessions[id] != this) return;
    _sessions.remove(id);
    _dialogs.dismissAll();
    _events?.cancel();
    if (_added) bind.sessionClose(sessionId: _session);
    if (error == null || error.isEmpty) return;
    _dialogs.show(
        (setState, close, context) => CustomAlertDialog(
            title: Text('${translate("Remote apps")} · $id'),
            content: Text(translate(error)),
            onCancel: close,
            onSubmit: close,
            actions: [dialogButton('OK', onPressed: close)]),
        tag: '$_session-error');
  }
}
