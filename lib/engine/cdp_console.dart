import 'dart:convert';

import 'browser_engine.dart';

/// DevTools protocol messages as console lines, for [ExtensionConsole].

/// The line for the Runtime / Log event [method] with [params]; null for
/// other events.
ConsoleEntry? consoleEntryOf(String method, Map<String, dynamic> params) {
  switch (method) {
    case 'Runtime.consoleAPICalled':
      final args = (params['args'] as List? ?? const []).whereType<Map>();
      final frames = (params['stackTrace'] as Map?)?['callFrames'] as List?;
      final frame = frames?.whereType<Map>().firstOrNull;
      return ConsoleEntry(
        switch (params['type']) {
          'error' || 'assert' => ConsoleLevel.error,
          'warning' => ConsoleLevel.warning,
          'info' => ConsoleLevel.info,
          _ => ConsoleLevel.log,
        },
        args.map((a) => describeRemoteObject(a, quoteStrings: false)).join(' '),
        source: _source(frame?['url'], frame?['lineNumber']),
      );
    case 'Runtime.exceptionThrown':
      final details = params['exceptionDetails'] as Map? ?? const {};
      return _thrown(details);
    case 'Log.entryAdded':
      final entry = params['entry'] as Map? ?? const {};
      return ConsoleEntry(
        switch (entry['level']) {
          'error' => ConsoleLevel.error,
          'warning' => ConsoleLevel.warning,
          'info' => ConsoleLevel.info,
          _ => ConsoleLevel.log,
        },
        '${entry['text'] ?? ''}',
        source: _source(entry['url'], entry['lineNumber']),
      );
  }
  return null;
}

/// The line for the reply to Runtime.evaluate.
ConsoleEntry evaluationEntryOf(Map<String, dynamic> reply) {
  final details = reply['exceptionDetails'];
  if (details is Map) return _thrown(details);
  final result = reply['result'];
  return ConsoleEntry(
    ConsoleLevel.result,
    result is Map ? describeRemoteObject(result) : 'undefined',
  );
}

ConsoleEntry _thrown(Map<dynamic, dynamic> details) {
  final exception = details['exception'];
  final description = exception is Map ? exception['description'] : null;
  return ConsoleEntry(
    ConsoleLevel.error,
    '${description ?? (exception is Map ? describeRemoteObject(exception) : null) ?? details['text'] ?? 'Error'}',
    source: _source(details['url'], details['lineNumber']),
  );
}

/// `background.js:12` for a script URL and a zero-based line.
String _source(Object? url, Object? line) {
  if (url is! String || url.isEmpty) return '';
  final name = Uri.tryParse(url)?.pathSegments.lastOrNull ?? url;
  return line is num
      ? '${name.isEmpty ? url : name}:${line.toInt() + 1}'
      : name;
}

/// A DevTools RemoteObject the way a console prints it.
String describeRemoteObject(
  Map<dynamic, dynamic> o, {
  bool quoteStrings = true,
}) {
  final type = o['type'];
  if (type == 'undefined') return 'undefined';
  if (o['subtype'] == 'null') return 'null';
  if (o['unserializableValue'] case final String v) return v;
  if (type == 'string') {
    final text = '${o['value'] ?? ''}';
    return quoteStrings ? jsonEncode(text) : text;
  }
  if (o.containsKey('value') && type != 'object') return '${o['value']}';
  final preview = o['preview'];
  if (preview is Map && preview['properties'] is List) {
    final array = o['subtype'] == 'array';
    final parts = [
      for (final p in (preview['properties'] as List).whereType<Map>())
        array ? _previewValue(p) : '${p['name']}: ${_previewValue(p)}',
      if (preview['overflow'] == true) '…',
    ];
    final body = parts.join(', ');
    if (array) return '[$body]';
    final name = '${o['className'] ?? ''}';
    return '${name.isEmpty || name == 'Object' ? '' : '$name '}{$body}';
  }
  if (o.containsKey('value')) return jsonEncode(o['value']);
  return '${o['description'] ?? type ?? ''}';
}

String _previewValue(Map<dynamic, dynamic> property) =>
    switch (property['type']) {
      'string' => jsonEncode('${property['value'] ?? ''}'),
      _ => '${property['value'] ?? property['type'] ?? ''}',
    };
