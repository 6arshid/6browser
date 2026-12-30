// Hosts one page in the real engine with every site request answered, so a
// script outside the app can measure what the engine does (see
// tool/echo_probe). Not part of the app.
//
//   flutter build windows --profile -t tool/engine_probe.dart
//   set PROBE_URL=http://127.0.0.1:8123/ && build\windows\x64\runner\Profile\6browser.exe
//
// PROBE_URL          the page to open
// PROBE_URL2         a page to open in a second tab (kept in the background)
// PROBE_CACHE        the profile folder (default: a new temporary folder)
// PROBE_SHARE_AUDIO  0 shares the screen without the computer's sound
// PROBE_ECHO_ALL     1 starts the engine with cancelAllEcho
// PROBE_HIDE_AFTER   hides the page after this many seconds, as switching to
//                    another tab does (PROBE_SHOW_AFTER shows it again)
// PROBE_EXTENSION    an unpacked extension's folder: loads it, reloads it,
//                    opens its background console and posts what happened
//                    to PROBE_REPORT as JSON
import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:browser6/engine/browser_engine.dart';
import 'package:browser6/engine/cef_engine.dart';
import 'package:browser6/features/screen_share/capture_sources.dart';
import 'package:flutter/material.dart';

Future<void> main() async {
  WidgetsFlutterBinding.ensureInitialized();
  final env = Platform.environment;
  final cache =
      env['PROBE_CACHE'] ??
      Directory.systemTemp.createTempSync('6b_probe').path;
  final engine = CefEngine(cachePath: cache);
  await engine.initialize(cancelAllEcho: env['PROBE_ECHO_ALL'] == '1');
  final view = engine.createView(initialUrl: env['PROBE_URL'] ?? 'about:blank');
  view.permissionRequests.listen((r) => r.respond(PermissionAnswer.allow));
  view.pageDialogs.listen((d) => d.respond(true, ''));
  final second = switch (env['PROBE_URL2']) {
    final url? => engine.createView(initialUrl: url),
    null => null,
  };
  second?.permissionRequests.listen((r) => r.respond(PermissionAnswer.allow));
  view.screenShareRequests.listen((r) async {
    final sources = await listCaptureSources();
    final screen =
        sources.where((s) => s.kind == CaptureKind.screen).firstOrNull ??
        sources.first;
    r.share(screen.id, audio: env['PROBE_SHARE_AUDIO'] != '0');
  });
  for (final (name, visible) in [
    ('PROBE_HIDE_AFTER', false),
    ('PROBE_SHOW_AFTER', true),
  ]) {
    if (int.tryParse(env[name] ?? '') case final seconds?) {
      Timer(Duration(seconds: seconds), () => view.setVisible(visible));
    }
  }
  if (env['PROBE_EXTENSION'] case final folder?) {
    unawaited(_probeExtension(engine, folder, env['PROBE_REPORT']));
  }
  runApp(
    MaterialApp(
      home: Scaffold(
        body: Row(
          children: [
            for (final v in [view, ?second])
              Expanded(
                child: ValueListenableBuilder<bool>(
                  valueListenable: v.isReady,
                  builder: (_, ready, _) =>
                      ready ? v.widget : const SizedBox.shrink(),
                ),
              ),
          ],
        ),
      ),
    ),
  );
}

/// Loads [folder] the way the Extensions page does, twice (a reload), then
/// talks to its background through the developer console.
Future<void> _probeExtension(
  CefEngine engine,
  String folder,
  String? reportUrl,
) async {
  final report = <String, Object?>{'scenario': 'extension'};
  try {
    final host = engine.extensions!;
    final id = await host.load(folder);
    report['id'] = id;
    report['reloadedId'] = await host.load(folder);
    ExtensionConsole? console;
    for (var i = 0; i < 20 && console == null; i++) {
      await Future<void>.delayed(const Duration(milliseconds: 500));
      console = await host.inspectBackground(id);
    }
    if (console == null) {
      report['error'] = 'no background to attach to';
    } else {
      final lines = <String>[];
      final sub = console.entries.listen(
        (e) => lines.add('${e.level.name}: ${e.text} [${e.source}]'),
      );
      String shown(ConsoleEntry e) => '${e.level.name}: ${e.text}';
      report['url'] = console.url;
      report['sum'] = shown(await console.evaluate('1 + 1'));
      report['runtimeId'] = shown(await console.evaluate('chrome.runtime.id'));
      report['promise'] = shown(
        await console.evaluate('Promise.resolve({a: 1, b: [1, 2]})'),
      );
      report['thrown'] = shown(await console.evaluate('nothing.here'));
      await console.evaluate(
        'console.log("from the console", {n: 1}); console.warn("careful")',
      );
      await Future<void>.delayed(const Duration(seconds: 1));
      report['lines'] = lines;
      await sub.cancel();
      await console.close();
      await host.unload(id);
      report['afterUnload'] = (await host.inspectBackground(id)) == null
          ? 'gone'
          : 'still there';
    }
  } on Object catch (e) {
    report['error'] = '$e';
  }
  if (reportUrl == null) {
    stdout.writeln(jsonEncode(report));
    return;
  }
  final client = HttpClient();
  final request = await client.postUrl(Uri.parse(reportUrl));
  request.write(jsonEncode(report));
  await (await request.close()).drain<void>();
  client.close();
}
