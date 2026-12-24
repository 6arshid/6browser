import 'package:browser6/data/database.dart';
import 'package:browser6/data/providers.dart';
import 'package:browser6/features/downloads/download_utils.dart';
import 'package:browser6/features/downloads/downloads_page.dart';
import 'package:browser6/features/settings/app_settings.dart';
import 'package:browser6/features/settings/settings_page.dart';
import 'package:browser6/features/tabs/tabs_controller.dart';
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/fake_engine.dart';

Download dl(int got, int total) => Download(
  id: 1,
  url: 'u',
  fileName: 'f',
  path: 'p',
  receivedBytes: got,
  totalBytes: total,
  state: 'inProgress',
  startedAt: DateTime(2026),
);

void main() {
  group('AppSettings.fromMap', () {
    test('defaults for empty map', () {
      final s = AppSettings.fromMap({});
      expect(s.themeMode, ThemeMode.system);
      expect(s.homeUrl, defaultHomeUrl);
      expect(s.searchTemplate, contains('%s'));
    });

    test('echo from all sound is cancelled unless turned off', () {
      expect(AppSettings.fromMap({}).cancelAllEcho, isTrue);
      expect(
        AppSettings.fromMap({echoCancellationKey: 'all'}).cancelAllEcho,
        isTrue,
      );
      expect(
        AppSettings.fromMap({echoCancellationKey: 'browser'}).cancelAllEcho,
        isFalse,
      );
    });

    test('extension developer mode is off unless turned on', () {
      expect(AppSettings.fromMap({}).extensionDeveloperMode, isFalse);
      expect(
        AppSettings.fromMap({extensionDeveloperModeKey: 'true'})
            .extensionDeveloperMode,
        isTrue,
      );
    });

    test('reads valid values', () {
      final s = AppSettings.fromMap({
        'themeMode': 'dark',
        'searchTemplate': 'https://duckduckgo.com/?q=%s',
        'homeUrl': ' https://example.com ',
      });
      expect(s.themeMode, ThemeMode.dark);
      expect(s.searchTemplate, 'https://duckduckgo.com/?q=%s');
      expect(s.homeUrl, 'https://example.com');
    });

    test('rejects a search template without %s and a bad theme', () {
      final s = AppSettings.fromMap({
        'themeMode': 'neon',
        'searchTemplate': 'https://nope.com/?q=',
      });
      expect(s.themeMode, ThemeMode.system);
      expect(s.searchTemplate, AppSettings.defaults.searchTemplate);
    });
  });

  group('Settings > Calls', () {
    Future<AppDatabase> pumpSettings(
      WidgetTester tester,
      FakeEngine engine,
    ) async {
      tester.view.physicalSize = const Size(1200, 4000);
      tester.view.devicePixelRatio = 1;
      addTearDown(tester.view.reset);
      final db = AppDatabase.inMemory();
      addTearDown(db.close);
      await tester.pumpWidget(
        ProviderScope(
          overrides: [
            engineProvider.overrideWithValue(engine),
            databaseProvider.overrideWithValue(db),
          ],
          child: const MaterialApp(home: SettingsPage()),
        ),
      );
      await tester.pump(const Duration(milliseconds: 50));
      return db;
    }

    Future<void> finish(WidgetTester tester) async {
      await tester.pumpWidget(const SizedBox());
      await tester.pump(const Duration(milliseconds: 10));
    }

    testWidgets('the switch is on, and turning it off is stored', (
      tester,
    ) async {
      final db = await pumpSettings(tester, FakeEngine());
      final toggle = find.byKey(const ValueKey('cancel-all-echo'));
      expect(tester.widget<SwitchListTile>(toggle).value, isTrue);
      expect(find.textContaining('restarts'), findsOneWidget);

      await tester.tap(toggle);
      for (var i = 0; i < 5; i++) {
        await tester.runAsync(
          () => Future<void>.delayed(const Duration(milliseconds: 20)),
        );
        await tester.pump(const Duration(milliseconds: 20));
      }
      expect(tester.widget<SwitchListTile>(toggle).value, isFalse);
      final stored = await tester.runAsync(
        () => db.getSetting(echoCancellationKey),
      );
      expect(stored, 'browser');
      await finish(tester);
    });

    testWidgets('is not offered where the engine cannot do it', (tester) async {
      await pumpSettings(tester, FakeEngine()..canCancelAllEcho = false);
      expect(find.byKey(const ValueKey('cancel-all-echo')), findsNothing);
      expect(find.text('Calls'), findsNothing);
      await finish(tester);
    });
  });

  test('fileNameOf handles Windows and POSIX paths', () {
    expect(fileNameOf(r'C:\Users\me\Downloads\a.zip', fallback: 'x'), 'a.zip');
    expect(fileNameOf('/home/me/a.zip', fallback: 'x'), 'a.zip');
    expect(fileNameOf('', fallback: 'x'), 'x');
  });

  test('formatBytes', () {
    expect(formatBytes(512), '512 B');
    expect(formatBytes(1536), '1.5 KB');
    expect(formatBytes(5 * 1024 * 1024), '5.0 MB');
    expect(formatBytes(300 * 1024 * 1024), '300 MB');
  });

  test('downloadProgress', () {
    expect(downloadProgress(dl(50, 100)), 0.5);
    expect(downloadProgress(dl(5, -1)), isNull);
    expect(downloadProgress(dl(200, 100)), 1.0);
  });
}
