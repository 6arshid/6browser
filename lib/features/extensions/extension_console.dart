import 'dart:async';

import 'package:flutter/material.dart';

import '../../engine/browser_engine.dart';

/// A console on an extension's background (service worker or background
/// page) for the people who write extensions: what it logs, the errors it
/// throws, and a line to run JavaScript in it.
class ExtensionConsolePage extends StatefulWidget {
  const ExtensionConsolePage({
    super.key,
    required this.name,
    required this.console,
  });

  /// The extension's name.
  final String name;

  /// Closed when the page goes away.
  final ExtensionConsole console;

  @override
  State<ExtensionConsolePage> createState() => _ExtensionConsolePageState();
}

class _ExtensionConsolePageState extends State<ExtensionConsolePage> {
  /// Older lines are dropped: a chatty extension must not eat the memory.
  static const _mostLines = 2000;

  final _lines = <ConsoleEntry>[];
  final _input = TextEditingController();
  final _inputFocus = FocusNode();
  final _scroll = ScrollController();
  StreamSubscription<ConsoleEntry>? _entries;
  bool _stopped = false;

  @override
  void initState() {
    super.initState();
    _entries = widget.console.entries.listen(_add);
    widget.console.done.then((_) {
      if (mounted) setState(() => _stopped = true);
    });
  }

  @override
  void dispose() {
    _entries?.cancel();
    widget.console.close();
    _input.dispose();
    _inputFocus.dispose();
    _scroll.dispose();
    super.dispose();
  }

  void _add(ConsoleEntry entry) {
    if (!mounted) return;
    // Follow new lines only while the reader is at the end.
    final atEnd =
        !_scroll.hasClients ||
        _scroll.position.pixels >= _scroll.position.maxScrollExtent - 40;
    setState(() {
      _lines.add(entry);
      if (_lines.length > _mostLines) {
        _lines.removeRange(0, _lines.length - _mostLines);
      }
    });
    if (atEnd) {
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (_scroll.hasClients) {
          _scroll.jumpTo(_scroll.position.maxScrollExtent);
        }
      });
    }
  }

  Future<void> _run(String text) async {
    final expression = text.trim();
    if (expression.isEmpty || _stopped) return;
    _input.clear();
    _inputFocus.requestFocus();
    _add(ConsoleEntry(ConsoleLevel.input, expression));
    _add(await widget.console.evaluate(expression));
  }

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    final scheme = theme.colorScheme;
    final mono = theme.textTheme.bodySmall!.copyWith(
      fontFamily: 'Consolas',
      fontFamilyFallback: const ['Menlo', 'monospace'],
      height: 1.35,
    );
    return Scaffold(
      appBar: AppBar(
        title: Text('Console: ${widget.name}'),
        actions: [
          IconButton(
            tooltip: 'Clear console',
            icon: const Icon(Icons.block),
            onPressed: _lines.isEmpty ? null : () => setState(_lines.clear),
          ),
        ],
      ),
      body: Column(
        children: [
          if (_stopped)
            MaterialBanner(
              content: const Text(
                'The background stopped, so this console is no longer '
                'attached. Open it again from the Extensions page.',
              ),
              actions: [
                TextButton(
                  onPressed: () => Navigator.of(context).maybePop(),
                  child: const Text('Close'),
                ),
              ],
            ),
          Expanded(
            child: _lines.isEmpty
                ? Center(
                    child: Padding(
                      padding: const EdgeInsets.all(24),
                      child: Text(
                        'Attached to ${widget.console.url}\n'
                        'console.log output and errors appear here.',
                        textAlign: TextAlign.center,
                        style: TextStyle(color: scheme.onSurfaceVariant),
                      ),
                    ),
                  )
                : SelectionArea(
                    child: ListView.builder(
                      controller: _scroll,
                      padding: const EdgeInsets.symmetric(vertical: 4),
                      itemCount: _lines.length,
                      itemBuilder: (context, i) =>
                          _ConsoleLine(entry: _lines[i], style: mono),
                    ),
                  ),
          ),
          const Divider(height: 1),
          Padding(
            padding: const EdgeInsets.fromLTRB(12, 4, 12, 8),
            child: Row(
              children: [
                Icon(Icons.chevron_right, size: 18, color: scheme.primary),
                const SizedBox(width: 4),
                Expanded(
                  child: TextField(
                    key: const ValueKey('console-input'),
                    controller: _input,
                    focusNode: _inputFocus,
                    autofocus: true,
                    enabled: !_stopped,
                    style: mono.copyWith(fontSize: 13),
                    // A bare prompt line, whatever the app's text fields
                    // look like.
                    decoration: const InputDecoration(
                      isDense: true,
                      filled: false,
                      border: InputBorder.none,
                      enabledBorder: InputBorder.none,
                      focusedBorder: InputBorder.none,
                      disabledBorder: InputBorder.none,
                      contentPadding: EdgeInsets.symmetric(vertical: 8),
                      hintText: 'Run JavaScript in the background',
                    ),
                    onSubmitted: _run,
                  ),
                ),
              ],
            ),
          ),
        ],
      ),
    );
  }
}

class _ConsoleLine extends StatelessWidget {
  const _ConsoleLine({required this.entry, required this.style});

  final ConsoleEntry entry;
  final TextStyle style;

  @override
  Widget build(BuildContext context) {
    final scheme = Theme.of(context).colorScheme;
    final dark = Theme.of(context).brightness == Brightness.dark;
    // Amber, as browsers' consoles show warnings; the theme has no such role.
    final warning = dark ? const Color(0xFFFFD27A) : const Color(0xFF7A4F00);
    final (IconData? icon, Color color, Color? fill) = switch (entry.level) {
      ConsoleLevel.error => (
        Icons.cancel_outlined,
        scheme.error,
        scheme.error.withValues(alpha: 0.08),
      ),
      ConsoleLevel.warning => (
        Icons.warning_amber_outlined,
        warning,
        const Color(0xFFFFB300).withValues(alpha: dark ? 0.12 : 0.16),
      ),
      ConsoleLevel.input => (Icons.chevron_right, scheme.primary, null),
      ConsoleLevel.result => (
        Icons.chevron_left,
        scheme.onSurfaceVariant,
        null,
      ),
      ConsoleLevel.info => (Icons.info_outline, scheme.onSurface, null),
      ConsoleLevel.log => (null, scheme.onSurface, null),
    };
    return Container(
      color: fill,
      padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 2),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          SizedBox(
            width: 22,
            child: icon == null ? null : Icon(icon, size: 14, color: color),
          ),
          Expanded(
            child: Text(entry.text, style: style.copyWith(color: color)),
          ),
          if (entry.source.isNotEmpty)
            Padding(
              padding: const EdgeInsets.only(left: 12),
              child: Text(
                entry.source,
                style: style.copyWith(color: scheme.onSurfaceVariant),
              ),
            ),
        ],
      ),
    );
  }
}
