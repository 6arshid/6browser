import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:archive/archive.dart';
import 'package:browser6/data/database.dart';
import 'package:browser6/data/providers.dart';
import 'package:browser6/engine/cdp_console.dart';
import 'package:browser6/features/extensions/crx.dart';
import 'package:browser6/features/extensions/extension_console.dart';
import 'package:browser6/features/extensions/extension_install.dart';
import 'package:browser6/features/extensions/extension_manifest.dart';
import 'package:browser6/features/extensions/extension_service.dart';
import 'package:browser6/features/extensions/extension_toolbar.dart';
import 'package:browser6/features/extensions/extensions_page.dart';
import 'package:browser6/features/settings/app_settings.dart';
import 'package:browser6/features/tabs/tabs_controller.dart';
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:browser6/engine/browser_engine.dart';

import 'support/fake_engine.dart';

/// Keeps the views it creates.
class RecordingEngine extends FakeEngine {
  final views = <FakeView>[];

  @override
  BrowserView createView({required String initialUrl, bool incognito = false}) {
    final v = FakeView(initialUrl, incognito: incognito);
    views.add(v);
    return v;
  }
}

/// uBlock Origin Lite's public key (from its Web Store package).
const ubolKey =
    'MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAqJE6DLdtfHXfeaGDSKdUuCvvb3pY'
    'EpH7jsuYMdExgIqmKRux2dknlJAnYkamBMcirGBfwCFjqE++TAkCs8AcrYLOGRRMt8oa7DXu'
    'FWzgtQpkwigI1+dnIuYLzERLQx/O02/p//fHdDQfxWKvySnN+VHdINOHsUD6OcoC5I7CXIBS'
    'rateRpRGpFxxR6F4nWvK3aq2j3L6A/qRg+pr0QVqL8p1TOJG+vSh234YHnsO9Dsys+VNbT0k'
    '0n8enCm/VsOCMjihgHpmftd1bSfSr8s1IwBuFdaLVQKghyDn1PvhFNBkuAXu+J/z0/o5Nio+'
    '/bIz406ECI9Qtkr9kqVboFDtzwIDAQAB';
const ubolId = 'ddkjiahejlhfcafbddmgiahcphecmpfh';

Uint8List zip(Map<String, Object> files) {
  final a = Archive();
  files.forEach(
    (name, content) => a.add(
      ArchiveFile.bytes(
        name,
        content is String ? utf8.encode(content) : content as List<int>,
      ),
    ),
  );
  return Uint8List.fromList(ZipEncoder().encodeBytes(a));
}

Uint8List u32(int v) =>
    (ByteData(4)..setUint32(0, v, Endian.little)).buffer.asUint8List();

List<int> varint(int v) {
  final out = <int>[];
  while (v >= 0x80) {
    out.add((v & 0x7f) | 0x80);
    v >>= 7;
  }
  return out..add(v);
}

/// A length-delimited protobuf field.
List<int> field(int number, List<int> value) => [
  ...varint(number << 3 | 2),
  ...varint(value.length),
  ...value,
];

/// A CRX3 package signed (in its header) by [keys]; [crxId] picks the
/// developer key, as in real Web Store packages.
Uint8List crx3(Uint8List zipBytes, List<Uint8List> keys, String crxId) {
  final idBytes = [
    for (var i = 0; i < 32; i += 2)
      (crxId.codeUnitAt(i) - 0x61) << 4 | (crxId.codeUnitAt(i + 1) - 0x61),
  ];
  final header = [
    for (final k in keys)
      ...field(2, [
        ...field(1, k),
        ...field(2, [9, 9]),
      ]),
    ...field(10000, field(1, idBytes)),
  ];
  return (BytesBuilder()
        ..add(ascii.encode('Cr24'))
        ..add(u32(3))
        ..add(u32(header.length))
        ..add(header)
        ..add(zipBytes))
      .toBytes();
}

const manifest = {
  'manifest_version': 3,
  'name': '__MSG_extName__',
  'version': '1.2',
  'default_locale': 'en',
  'action': {
    'default_popup': 'popup.html',
    'default_icon': {'16': 'i16.png', '48': 'i48.png'},
  },
  'options_ui': {'page': 'options.html'},
  'permissions': ['storage', 'tabs', 'declarativeNetRequest'],
  'host_permissions': ['https://*.example.com/*'],
};

Map<String, Object> extensionFiles([Map<String, Object> m = manifest]) => {
  'manifest.json': jsonEncode(m),
  '_locales/en/messages.json': jsonEncode({
    'extName': {'message': 'Blocker'},
  }),
  'popup.html': '<p>hi</p>',
  'i48.png': [1, 2, 3],
};

void main() {
  group('crx', () {
    test('extension id of a real key', () {
      expect(extensionIdForKey(base64.decode(ubolKey)), ubolId);
    });

    test('picks the developer key of a CRX3 package', () {
      final store = Uint8List.fromList(List.generate(40, (i) => i));
      final developer = base64.decode(ubolKey);
      final bytes = crx3(zip({'a': 'b'}), [store, developer], ubolId);
      expect(crxPublicKey(bytes), ubolKey);
      expect(crxPublicKey(bytes, expectedId: ubolId), ubolKey);
      expect(crxPublicKey(bytes, expectedId: 'a' * 32), isNull);
      expect(crxPublicKey(zip({'a': 'b'})), isNull);
    });
  });

  group('ExtensionManifest', () {
    final m = ExtensionManifest.parse(
      jsonEncode(manifest),
      readMessages: (l) => l == 'en'
          ? jsonEncode({
              'EXTNAME': {'message': 'Blocker'},
            })
          : null,
    );

    test('reads name, pages and icons', () {
      expect(m.name, 'Blocker');
      expect(m.isTheme, isFalse);
      expect(m.popup, 'popup.html');
      expect(m.optionsPage, 'options.html');
      expect(m.icon(16), 'i16.png');
      expect(m.icon(32), 'i48.png');
      expect(m.icon(128), 'i48.png');
    });

    test('warnings like Chrome', () {
      expect(m.warnings, [
        'Read and change your data on example.com',
        'Read your browsing history',
        'Block content on any page',
      ]);
      final all = ExtensionManifest.parse(
        jsonEncode({
          'content_scripts': [
            {
              'matches': ['<all_urls>'],
            },
          ],
        }),
      );
      expect(all.warnings, ['Read and change all your data on all websites']);
    });

    test('tolerates a byte order mark and comments', () {
      final m = ExtensionManifest.parse(
        '﻿{\n  // comment\n  "name": "A // not a comment", /* x */\n'
        '  "version": "1"\n}',
      );
      expect(m.name, 'A // not a comment');
    });
  });

  group('ExtensionsController', () {
    late Directory root;
    late FakeExtensionHost host;
    late ProviderContainer c;

    ProviderContainer container() => ProviderContainer(
      overrides: [
        engineProvider.overrideWithValue(FakeEngine()..extensions = host),
        extensionsDirProvider.overrideWith((ref) async => root),
      ],
    );

    setUp(() {
      root = Directory.systemTemp.createTempSync('ext_test');
      host = FakeExtensionHost();
      c = container();
    });

    tearDown(() {
      c.dispose();
      root.deleteSync(recursive: true);
    });

    ExtensionsController ctl() => c.read(extensionsProvider.notifier);

    test('installs a Web Store package under its store id', () async {
      final bytes = crx3(zip(extensionFiles()), [
        base64.decode(ubolKey),
      ], ubolId);
      final x = await ctl().installBytes(bytes, webStoreId: ubolId);
      expect(x.id, ubolId);
      expect(x.name, 'Blocker');
      expect(x.popupUrl, 'chrome-extension://$ubolId/popup.html');
      expect(host.loaded.keys, [ubolId]);
      final written = jsonDecode(
        File('${root.path}/$ubolId/manifest.json').readAsStringSync(),
      );
      expect(written['key'], ubolKey);
      expect(File('${root.path}/extensions.json').existsSync(), isTrue);
    });

    test('a theme is refused', () async {
      final bytes = zip({
        'manifest.json': jsonEncode({'name': 'T', 'theme': {}}),
      });
      await expectLater(
        ctl().installBytes(bytes),
        throwsA(isA<NotAnExtensionException>()),
      );
    });

    test('installed extensions load again at the next start', () async {
      await ctl().installBytes(
        crx3(zip(extensionFiles()), [base64.decode(ubolKey)], ubolId),
      );
      await ctl().setPinned(ubolId, true);
      c.dispose();
      host = FakeExtensionHost();
      c = container();
      await ctl().loadInstalled();
      final x = c.read(extensionsProvider).single;
      expect(x.pinned, isTrue);
      expect(x.running, isTrue);
      expect(host.loaded.keys, [ubolId]);
    });

    test('turning off applies at the next start; removing deletes', () async {
      await ctl().installBytes(
        crx3(zip(extensionFiles()), [base64.decode(ubolKey)], ubolId),
      );
      await ctl().setEnabled(ubolId, false);
      expect(c.read(extensionsProvider).single.pendingRestart, isTrue);
      expect(host.loaded, contains(ubolId)); // data kept, still running

      c.dispose();
      host = FakeExtensionHost();
      c = container();
      await ctl().loadInstalled();
      expect(host.loaded, isEmpty);
      await ctl().setEnabled(ubolId, true);
      expect(host.loaded.keys, [ubolId]);

      await ctl().remove(ubolId);
      expect(host.loaded, isEmpty);
      expect(c.read(extensionsProvider), isEmpty);
      expect(Directory('${root.path}/$ubolId').existsSync(), isFalse);
    });

    test('load unpacked keeps the folder in place', () async {
      final dir = Directory('${root.path}/../ext_src_${root.hashCode}')
        ..createSync();
      addTearDown(() => dir.deleteSync(recursive: true));
      final archive = ZipDecoder().decodeBytes(zip(extensionFiles()));
      for (final f in archive) {
        File('${dir.path}/${f.name}')
          ..createSync(recursive: true)
          ..writeAsBytesSync(f.readBytes()!);
      }
      final x = await ctl().loadUnpacked(dir.path);
      expect(x.copied, isFalse);
      await ctl().remove(x.id);
      expect(dir.existsSync(), isTrue);
    });
  });

  group('developer tools', () {
    late Directory root;
    late Directory source;
    late FakeExtensionHost host;
    late ProviderContainer c;

    setUp(() {
      root = Directory.systemTemp.createTempSync('ext_dev');
      source = Directory('${root.path}/src/myext')..createSync(recursive: true);
      host = FakeExtensionHost();
      c = ProviderContainer(
        overrides: [
          engineProvider.overrideWithValue(FakeEngine()..extensions = host),
          extensionsDirProvider.overrideWith((ref) async => root),
        ],
      );
    });

    tearDown(() {
      c.dispose();
      root.deleteSync(recursive: true);
    });

    ExtensionsController ctl() => c.read(extensionsProvider.notifier);

    void write(Map<String, Object> m) =>
        File('${source.path}/manifest.json').writeAsStringSync(jsonEncode(m));

    test('reload reads the changed files and loads them again', () async {
      write({'manifest_version': 3, 'name': 'Mine', 'version': '1'});
      final x = await ctl().loadUnpacked(source.path);
      await ctl().setPinned(x.id, true);
      expect(x.manifest.backgroundKind, isNull);

      write({
        'manifest_version': 3,
        'name': 'Mine, improved',
        'version': '2',
        'background': {'service_worker': 'sw.js'},
      });
      final fresh = await ctl().reload(x.id);
      expect(fresh.name, 'Mine, improved');
      expect(fresh.manifest.backgroundKind, 'service worker');
      expect(host.loads[source.path], 2);
      final listed = c.read(extensionsProvider).single;
      expect(listed.name, 'Mine, improved');
      expect(listed.pinned, isTrue);
      expect(listed.copied, isFalse);
      expect(listed.error, isNull);
    });

    test('a reload the engine rejects keeps the reason', () async {
      write({'manifest_version': 3, 'name': 'Mine', 'version': '1'});
      final x = await ctl().loadUnpacked(source.path);
      host.failNextLoad = 'Manifest is not valid';
      await expectLater(ctl().reload(x.id), throwsStateError);
      final listed = c.read(extensionsProvider).single;
      expect(listed.error, contains('Manifest is not valid'));
      expect(listed.name, 'Mine');

      // Fixed: the next reload clears it.
      await ctl().reload(x.id);
      expect(c.read(extensionsProvider).single.error, isNull);
    });

    test('a reload with broken JSON says so', () async {
      write({'manifest_version': 3, 'name': 'Mine', 'version': '1'});
      final x = await ctl().loadUnpacked(source.path);
      File('${source.path}/manifest.json').writeAsStringSync('{ nope');
      await expectLater(ctl().reload(x.id), throwsFormatException);
      expect(
        c.read(extensionsProvider).single.error,
        contains('manifest.json is not valid'),
      );
      expect(host.loads[source.path], 1);
    });

    test('background kinds', () {
      ExtensionManifest of(Map<String, Object> more) =>
          ExtensionManifest.parse(jsonEncode({'name': 'x', ...more}));
      expect(
        of({
          'background': {'service_worker': 'a.js'},
        }).backgroundKind,
        'service worker',
      );
      expect(
        of({
          'background': {
            'scripts': ['a.js'],
          },
        }).backgroundKind,
        'background page',
      );
      expect(
        of({
          'background': {'page': 'bg.html'},
        }).backgroundKind,
        'background page',
      );
      expect(of({}).backgroundKind, isNull);
    });
  });

  group('extensions page, developer mode', () {
    late Directory root;
    late Directory source;
    late FakeExtensionHost host;
    late AppDatabase db;

    setUp(() {
      root = Directory.systemTemp.createTempSync('ext_page');
      source = Directory('${root.path}/src/myext')..createSync(recursive: true);
      File('${source.path}/manifest.json').writeAsStringSync(
        jsonEncode({
          'manifest_version': 3,
          'name': 'Mine',
          'version': '1',
          'background': {'service_worker': 'sw.js'},
        }),
      );
      host = FakeExtensionHost();
      db = AppDatabase.inMemory();
    });

    tearDown(() async {
      await db.close();
      root.deleteSync(recursive: true);
    });

    /// The page with one unpacked extension loaded.
    Future<String> pumpPage(WidgetTester tester) async {
      tester.view.physicalSize = const Size(1400, 1000);
      tester.view.devicePixelRatio = 1;
      addTearDown(tester.view.reset);
      late String id;
      await tester.pumpWidget(
        ProviderScope(
          overrides: [
            engineProvider.overrideWithValue(FakeEngine()..extensions = host),
            extensionsDirProvider.overrideWith((ref) async => root),
            databaseProvider.overrideWithValue(db),
          ],
          child: MaterialApp(
            home: Consumer(
              builder: (context, ref, _) {
                ref.watch(extensionsProvider);
                return const ExtensionsPage();
              },
            ),
          ),
        ),
      );
      final container = ProviderScope.containerOf(
        tester.element(find.byType(ExtensionsPage)),
      );
      await tester.runAsync(() async {
        id =
            (await container
                    .read(extensionsProvider.notifier)
                    .loadUnpacked(source.path))
                .id;
      });
      await tester.pump();
      return id;
    }

    Future<void> turnOn(WidgetTester tester) async {
      await tester.tap(find.byKey(const ValueKey('developer-mode')));
      // The database answers over a stream: give it time to come round.
      for (var i = 0; i < 5; i++) {
        await tester.runAsync(
          () => Future<void>.delayed(const Duration(milliseconds: 20)),
        );
        await tester.pump(const Duration(milliseconds: 20));
      }
    }

    /// Unmounts, so drift's stream subscriptions cancel, and flushes their
    /// timers.
    Future<void> finish(WidgetTester tester) async {
      await tester.pumpWidget(const SizedBox());
      await tester.pump(const Duration(milliseconds: 10));
    }

    testWidgets('is off at first and hides the tools', (tester) async {
      final id = await pumpPage(tester);
      expect(find.text('Mine  1'), findsOneWidget);
      expect(find.byKey(const ValueKey('load-unpacked')), findsNothing);
      expect(find.byKey(ValueKey('reload-$id')), findsNothing);
      expect(find.byKey(ValueKey('console-$id')), findsNothing);
      await finish(tester);
    });

    testWidgets('shows the tools and is remembered', (tester) async {
      final id = await pumpPage(tester);
      await turnOn(tester);
      expect(find.byKey(const ValueKey('load-unpacked')), findsOneWidget);
      expect(find.byKey(ValueKey('reload-$id')), findsOneWidget);
      expect(find.byKey(ValueKey('console-$id')), findsOneWidget);
      expect(
        find.text('Manifest V3 · unpacked folder · service worker'),
        findsOneWidget,
      );
      late String? stored;
      await tester.runAsync(
        () async => stored = await db.getSetting(extensionDeveloperModeKey),
      );
      expect(stored, 'true');
      await finish(tester);
    });

    testWidgets('Reload loads the folder again', (tester) async {
      final id = await pumpPage(tester);
      await turnOn(tester);
      await tester.runAsync(() async {
        await tester.tap(find.byKey(ValueKey('reload-$id')));
        await Future<void>.delayed(const Duration(milliseconds: 100));
      });
      await tester.pump();
      expect(host.loads[source.path], 2);
      expect(find.text('"Mine" reloaded'), findsOneWidget);
      await tester.pumpAndSettle(const Duration(seconds: 5));
      await finish(tester);
    });

    testWidgets('Background console opens, or says nothing is running', (
      tester,
    ) async {
      final id = await pumpPage(tester);
      await turnOn(tester);
      await tester.tap(find.byKey(ValueKey('console-$id')));
      await tester.pump();
      await tester.pump();
      expect(find.textContaining('is not running right now'), findsOneWidget);

      final console = host.console = FakeExtensionConsole();
      await tester.tap(find.byKey(ValueKey('console-$id')));
      await tester.pumpAndSettle();
      expect(find.text('Console: Mine'), findsOneWidget);

      await tester.pageBack();
      await tester.pumpAndSettle(const Duration(seconds: 5));
      expect(console.closed, isTrue);
      await finish(tester);
    });
  });

  group('extension console', () {
    Future<FakeExtensionConsole> pumpConsole(WidgetTester tester) async {
      final console = FakeExtensionConsole();
      await tester.pumpWidget(
        MaterialApp(
          home: ExtensionConsolePage(name: 'Mine', console: console),
        ),
      );
      return console;
    }

    testWidgets('shows what the background logs', (tester) async {
      final console = await pumpConsole(tester);
      expect(find.textContaining('Attached to'), findsOneWidget);
      console.controller
        ..add(
          const ConsoleEntry(ConsoleLevel.log, 'started', source: 'sw.js:1'),
        )
        ..add(const ConsoleEntry(ConsoleLevel.error, 'TypeError: x is null'));
      await tester.pump();
      await tester.pump();
      expect(find.text('started'), findsOneWidget);
      expect(find.text('sw.js:1'), findsOneWidget);
      expect(find.text('TypeError: x is null'), findsOneWidget);
      expect(find.byIcon(Icons.cancel_outlined), findsOneWidget);
    });

    testWidgets('runs what is typed and shows the result', (tester) async {
      final console = await pumpConsole(tester);
      await tester.enterText(
        find.byKey(const ValueKey('console-input')),
        ' chrome.runtime.id ',
      );
      await tester.testTextInput.receiveAction(TextInputAction.done);
      await tester.pump();
      await tester.pump();
      expect(console.evaluated, ['chrome.runtime.id']);
      expect(find.text('chrome.runtime.id'), findsOneWidget);
      expect(find.text('result of chrome.runtime.id'), findsOneWidget);

      await tester.tap(find.byTooltip('Clear console'));
      await tester.pump();
      expect(find.text('result of chrome.runtime.id'), findsNothing);
    });

    testWidgets('says when the background stopped', (tester) async {
      final console = await pumpConsole(tester);
      console.stop();
      await tester.pump();
      await tester.pump();
      expect(find.textContaining('The background stopped'), findsOneWidget);
      final input = tester.widget<TextField>(
        find.byKey(const ValueKey('console-input')),
      );
      expect(input.enabled, isFalse);
    });

    testWidgets('keeps only the newest lines', (tester) async {
      final console = await pumpConsole(tester);
      for (var i = 0; i < 2100; i++) {
        console.controller.add(ConsoleEntry(ConsoleLevel.log, 'line $i'));
      }
      await tester.pump();
      await tester.pump();
      final list = tester.widget<ListView>(find.byType(ListView));
      expect(list.childrenDelegate.estimatedChildCount, 2000);
    });
  });

  group('DevTools messages as console lines', () {
    test('console.log with a string, a number and an object', () {
      final e = consoleEntryOf('Runtime.consoleAPICalled', {
        'type': 'log',
        'args': [
          {'type': 'string', 'value': 'count'},
          {'type': 'number', 'value': 3, 'description': '3'},
          {
            'type': 'object',
            'className': 'Object',
            'description': 'Object',
            'preview': {
              'overflow': false,
              'properties': [
                {'name': 'a', 'type': 'number', 'value': '1'},
                {'name': 'b', 'type': 'string', 'value': 'x'},
              ],
            },
          },
        ],
        'stackTrace': {
          'callFrames': [
            {
              'url': 'chrome-extension://abc/js/background.js',
              'lineNumber': 11,
            },
          ],
        },
      })!;
      expect(e.level, ConsoleLevel.log);
      expect(e.text, 'count 3 {a: 1, b: "x"}');
      expect(e.source, 'background.js:12');
    });

    test('levels', () {
      ConsoleLevel of(String type) => consoleEntryOf(
        'Runtime.consoleAPICalled',
        {'type': type, 'args': <Object>[]},
      )!.level;
      expect(of('warning'), ConsoleLevel.warning);
      expect(of('error'), ConsoleLevel.error);
      expect(of('assert'), ConsoleLevel.error);
      expect(of('info'), ConsoleLevel.info);
      expect(of('debug'), ConsoleLevel.log);
    });

    test('an uncaught exception and a browser log entry', () {
      final thrown = consoleEntryOf('Runtime.exceptionThrown', {
        'exceptionDetails': {
          'text': 'Uncaught',
          'url': 'chrome-extension://abc/sw.js',
          'lineNumber': 0,
          'exception': {
            'type': 'object',
            'subtype': 'error',
            'description': 'TypeError: x is not a function\n    at sw.js:1:1',
          },
        },
      })!;
      expect(thrown.level, ConsoleLevel.error);
      expect(thrown.text, startsWith('TypeError: x is not a function'));
      expect(thrown.source, 'sw.js:1');

      final entry = consoleEntryOf('Log.entryAdded', {
        'entry': {'level': 'warning', 'text': 'Blocked by CSP', 'url': ''},
      })!;
      expect(entry.level, ConsoleLevel.warning);
      expect(entry.text, 'Blocked by CSP');
      expect(entry.source, '');
      expect(consoleEntryOf('Target.targetCreated', {}), isNull);
    });

    test('evaluation results', () {
      String of(Map<String, dynamic> result) =>
          evaluationEntryOf({'result': result}).text;
      expect(of({'type': 'string', 'value': 'hi'}), '"hi"');
      expect(of({'type': 'number', 'value': 2, 'description': '2'}), '2');
      expect(of({'type': 'undefined'}), 'undefined');
      expect(of({'type': 'object', 'subtype': 'null', 'value': null}), 'null');
      expect(of({'type': 'number', 'unserializableValue': 'NaN'}), 'NaN');
      expect(
        of({
          'type': 'object',
          'subtype': 'array',
          'className': 'Array',
          'description': 'Array(2)',
          'preview': {
            'properties': [
              {'name': '0', 'type': 'number', 'value': '1'},
              {'name': '1', 'type': 'string', 'value': 'a'},
            ],
          },
        }),
        '[1, "a"]',
      );
      expect(
        of({
          'type': 'function',
          'className': 'Function',
          'description': 'function f() {}',
        }),
        'function f() {}',
      );
      final thrown = evaluationEntryOf({
        'result': {'type': 'object', 'subtype': 'error'},
        'exceptionDetails': {
          'text': 'Uncaught',
          'exception': {
            'type': 'object',
            'description': 'ReferenceError: nope is not defined',
          },
        },
      });
      expect(thrown.level, ConsoleLevel.error);
      expect(thrown.text, 'ReferenceError: nope is not defined');
    });
  });

  testWidgets('install dialog lists warnings', (tester) async {
    final (m, icon) = readPackage(zip(extensionFiles()));
    await tester.pumpWidget(
      MaterialApp(
        home: ExtensionInstallDialog(manifest: m, icon: icon),
      ),
    );
    expect(find.text('Add "Blocker"?'), findsOneWidget);
    expect(find.text('Read your browsing history'), findsOneWidget);
    expect(find.text('Add extension'), findsOneWidget);
  });

  testWidgets('extensions page without engine support', (tester) async {
    await tester.pumpWidget(
      ProviderScope(
        overrides: [engineProvider.overrideWithValue(FakeEngine())],
        child: const MaterialApp(home: ExtensionsPage()),
      ),
    );
    expect(find.textContaining('not supported yet'), findsOneWidget);
  });

  testWidgets('popup sizes itself to the page and closes on window.close', (
    tester,
  ) async {
    final engine = RecordingEngine();
    await tester.pumpWidget(
      MaterialApp(
        home: Builder(
          builder: (context) => TextButton(
            onPressed: () => showDialog<void>(
              context: context,
              builder: (_) => Center(
                child: ExtensionPopupView(
                  engine: engine,
                  url: 'chrome-extension://$ubolId/popup.html',
                ),
              ),
            ),
            child: const Text('open'),
          ),
        ),
      ),
    );
    await tester.tap(find.text('open'));
    await tester.pump();
    final view = engine.views.single;
    expect(view.url.value, 'chrome-extension://$ubolId/popup.html');

    // Load finished: the size/close helper is injected.
    view.isLoading.value = true;
    view.isLoading.value = false;
    expect(view.scripts.single, contains('ResizeObserver'));

    view.scriptController.add(
      jsonEncode({'extensionPopup': 'size', 'width': 300, 'height': 2000}),
    );
    await tester.pumpAndSettle();
    final box = tester.getSize(find.byType(ExtensionPopupView));
    expect(box, const Size(300, 600)); // Chrome's maximum height

    view.scriptController.add(jsonEncode({'extensionPopup': 'close'}));
    await tester.pumpAndSettle();
    expect(find.byType(ExtensionPopupView), findsNothing);
    expect(view.disposed, isTrue);
  });
}
