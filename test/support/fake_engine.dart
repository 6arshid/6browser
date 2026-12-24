import 'dart:async';

import 'package:browser6/engine/browser_engine.dart';
import 'package:flutter/widgets.dart';

class FakeView implements BrowserView {
  FakeView(String initial, {this.incognito = false})
    : url = ValueNotifier(initial);

  @override
  final bool incognito;
  bool disposed = false;
  @override
  final ValueNotifier<String> url;
  @override
  final ValueNotifier<String> title = ValueNotifier('');
  @override
  final ValueNotifier<bool> isLoading = ValueNotifier(false);
  @override
  final ValueNotifier<bool> isReady = ValueNotifier(true);

  /// The page's keyboard focus, like the real engine's view.
  final pageFocus = FocusNode(debugLabel: 'fake page');
  @override
  late final Widget widget = Focus(
    focusNode: pageFocus,
    child: const SizedBox.expand(),
  );
  @override
  bool get supportsStop => false;
  @override
  Future<void> load(String url) async => this.url.value = url;
  @override
  Future<void> goBack() async => backs++;
  int backs = 0;
  int forwards = 0;
  @override
  Future<void> goForward() async => forwards++;
  int reloads = 0;
  @override
  Future<void> reload() async => reloads++;
  @override
  Future<void> stop() async {}
  int hardReloads = 0;
  @override
  Future<void> reloadIgnoringCache() async => hardReloads++;
  @override
  Future<void> openDevTools() async {}
  @override
  bool get supportsPageTools => true;
  @override
  final ValueNotifier<double> zoom = ValueNotifier(1);
  @override
  Future<void> zoomStep(int direction) async => zoom.value = direction == 0
      ? 1
      : zoom.value * (direction > 0 ? 1.1 : 1 / 1.1);
  final finds = <String>[];
  @override
  Future<void> find(
    String text, {
    bool forward = true,
    bool findNext = false,
  }) async {
    finds.add('${forward ? '>' : '<'}${findNext ? '+' : ''}$text');
    findResult.value = FindResult(count: 3, active: forward ? 1 : 3);
  }

  bool findStopped = false;
  @override
  Future<void> stopFinding() async => findStopped = true;
  @override
  final ValueNotifier<FindResult> findResult = ValueNotifier(FindResult.none);
  int prints = 0;
  @override
  Future<void> printPage() async => prints++;
  final contextMenuController = StreamController<PageContextMenu>.broadcast();
  final editCommands = <EditCommand>[];
  final downloads = <String>[];
  @override
  Stream<PageContextMenu> get contextMenus => contextMenuController.stream;
  final newTabController = StreamController<NewTabRequest>.broadcast();
  @override
  Stream<NewTabRequest> get newTabRequests => newTabController.stream;
  final externalLinkController =
      StreamController<ExternalLinkRequest>.broadcast();
  @override
  Stream<ExternalLinkRequest> get externalLinks =>
      externalLinkController.stream;
  final unhandledKeyController = StreamController<PageKey>.broadcast();
  @override
  Stream<PageKey> get unhandledKeys => unhandledKeyController.stream;
  final permissionController = StreamController<PermissionRequest>.broadcast();
  @override
  Stream<PermissionRequest> get permissionRequests =>
      permissionController.stream;
  final screenShareController =
      StreamController<ScreenShareRequest>.broadcast();
  @override
  Stream<ScreenShareRequest> get screenShareRequests =>
      screenShareController.stream;
  final pageDialogController = StreamController<PageDialogRequest>.broadcast();
  @override
  Stream<PageDialogRequest> get pageDialogs => pageDialogController.stream;
  bool visible = true;
  @override
  void setVisible(bool visible) => this.visible = visible;
  int focusRequests = 0;
  @override
  void focus() {
    focusRequests++;
    pageFocus.requestFocus();
  }

  @override
  Future<void> editCommand(EditCommand command) async =>
      editCommands.add(command);
  @override
  Future<void> download(String url) async => downloads.add(url);
  @override
  Future<void> inspectAt(Offset pagePosition) async {}

  /// Scripts run in the page, and messages the page sends back.
  final scripts = <String>[];
  final scriptController = StreamController<String>.broadcast();
  @override
  Future<void> runScript(String script) async => scripts.add(script);
  @override
  String get scriptPostFunction => 'function (m) { fakePost(m); }';
  @override
  Stream<String> get scriptMessages => scriptController.stream;

  @override
  Future<void> dispose() async => disposed = true;
}

class FakeEngine implements BrowserEngine {
  final downloadController = StreamController<DownloadEvent>.broadcast();

  @override
  Stream<DownloadEvent> get downloads => downloadController.stream;

  /// What the app asked for when it started the engine.
  bool? cancelAllEcho;

  @override
  Future<void> initialize({bool cancelAllEcho = false}) async =>
      this.cancelAllEcho = cancelAllEcho;

  @override
  bool canCancelAllEcho = true;
  @override
  BrowserView createView({
    required String initialUrl,
    bool incognito = false,
  }) => FakeView(initialUrl, incognito: incognito);
  @override
  Future<void> shutdown() async {}

  /// Null: the engine cannot run extensions.
  @override
  ExtensionHost? extensions;

  /// Site permission changes made in the settings, in order.
  final sitePermissionChanges =
      <({String origin, Set<SitePermission> permissions, bool? allowed})>[];

  @override
  Future<void> setSitePermission(
    String origin,
    Set<SitePermission> permissions,
    bool? allowed,
  ) async => sitePermissionChanges.add((
    origin: origin,
    permissions: permissions,
    allowed: allowed,
  ));
}

/// Records what was loaded; ids are the folder names.
class FakeExtensionHost implements ExtensionHost {
  final loaded = <String, String>{};

  @override
  Future<String> load(String path) async {
    final id = path
        .replaceAll(r'\', '/')
        .split('/')
        .lastWhere((s) => s.isNotEmpty);
    if (failNextLoad case final message?) {
      failNextLoad = null;
      throw StateError(message);
    }
    loads[path] = (loads[path] ?? 0) + 1;
    loaded[id] = path;
    return id;
  }

  @override
  Future<void> unload(String id) async => loaded.remove(id);

  /// How many times each path was loaded (a reload loads it again).
  final loads = <String, int>{};

  /// Makes the next [load] fail with this message.
  String? failNextLoad;

  /// The console [inspectBackground] opens; null: nothing is running.
  FakeExtensionConsole? console;

  @override
  Future<ExtensionConsole?> inspectBackground(String id) async => console;
}

class FakeExtensionConsole implements ExtensionConsole {
  final controller = StreamController<ConsoleEntry>.broadcast();
  final evaluated = <String>[];
  final _done = Completer<void>();
  bool closed = false;

  @override
  String get url => 'chrome-extension://fake/background.js';

  @override
  Stream<ConsoleEntry> get entries => controller.stream;

  @override
  Future<ConsoleEntry> evaluate(String expression) async {
    evaluated.add(expression);
    return ConsoleEntry(ConsoleLevel.result, 'result of $expression');
  }

  @override
  Future<void> get done => _done.future;

  /// The background stopped.
  void stop() => _done.complete();

  @override
  Future<void> close() async => closed = true;
}
