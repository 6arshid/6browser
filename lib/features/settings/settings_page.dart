import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../data/providers.dart';
import '../passwords/password_store.dart';
import '../passwords/passwords_page.dart';
import '../profiles/profiles.dart';
import '../profiles/profiles_page.dart';
import '../site_permissions/site_permissions_page.dart';
import '../tabs/tabs_controller.dart';
import '../voice/voice_panel.dart';
import '../voice/voice_settings.dart';
import 'app_settings.dart';
import 'appearance_settings.dart';
import 'factory_reset.dart';

class SettingsPage extends ConsumerStatefulWidget {
  const SettingsPage({super.key});

  @override
  ConsumerState<SettingsPage> createState() => _SettingsPageState();
}

class _SettingsPageState extends ConsumerState<SettingsPage> {
  static const _custom = 'custom';
  late final TextEditingController _home;
  late final TextEditingController _template;
  bool _resetting = false;

  Future<void> _factoryReset() async {
    final confirmed = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        title: const Text('Factory reset 6browser?'),
        content: Text(
          'Permanently delete all settings, bookmarks, history, shortcuts, '
          'saved passwords, installed themes, download records, cookies, '
          'saved site data and sign-ins'
          '${ref.read(activeProfileProvider) == null ? '' : ' of this profile (other profiles keep theirs)'}'
          '. All tabs and active downloads will close. '
          'Downloaded files are kept.\n\n'
          'The browser will close. Reopen it to finish resetting. '
          'This cannot be undone.',
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('Cancel'),
          ),
          FilledButton(
            onPressed: () => Navigator.pop(context, true),
            child: const Text('Reset everything'),
          ),
        ],
      ),
    );
    if (confirmed != true || !mounted) return;
    setState(() => _resetting = true);
    try {
      await ref.read(factoryResetProvider)();
    } catch (_) {
      if (!mounted) return;
      setState(() => _resetting = false);
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text(
            'Reset could not finish. Close and reopen 6browser to retry.',
          ),
        ),
      );
    }
  }

  @override
  void initState() {
    super.initState();
    final s = ref.read(appSettingsProvider);
    _home = TextEditingController(
      text: s.homeUrl == defaultHomeUrl ? '' : s.homeUrl,
    );
    _template = TextEditingController(text: s.searchTemplate);
  }

  @override
  void dispose() {
    _home.dispose();
    _template.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final s = ref.watch(appSettingsProvider);
    final db = ref.read(databaseProvider);
    final title = Theme.of(context).textTheme.titleMedium;
    final muted = Theme.of(context).colorScheme.onSurfaceVariant;
    final preset = searchEngines
        .where((e) => e.template == s.searchTemplate)
        .map((e) => e.template)
        .firstOrNull;

    return Scaffold(
      appBar: AppBar(title: const Text('Settings')),
      body: AbsorbPointer(
        absorbing: _resetting,
        child: Align(
          alignment: Alignment.topCenter,
          child: ConstrainedBox(
            constraints: const BoxConstraints(maxWidth: 760),
            child: ListView(
              padding: const EdgeInsets.fromLTRB(16, 8, 16, 32),
              children: [
                if (currentProfile(ref) case final me?)
                  _Section(
                    icon: Icons.people_outline,
                    title: 'Profiles',
                    child: ListTile(
                      contentPadding: EdgeInsets.zero,
                      leading: ProfileAvatar(profile: me, radius: 18),
                      title: Text(me.name),
                      subtitle: const Text(
                        'This window. Add, open, rename or delete profiles',
                      ),
                      trailing: const Icon(Icons.chevron_right),
                      onTap: () => Navigator.of(context).push(
                        MaterialPageRoute<void>(
                          builder: (_) => const ProfilesPage(),
                        ),
                      ),
                    ),
                  ),
                const _Section(
                  icon: Icons.palette_outlined,
                  title: 'Appearance',
                  child: AppearanceSettings(),
                ),
                _Section(
                  icon: Icons.search,
                  title: 'Search engine',
                  child: Column(
                    children: [
                      DropdownButtonFormField<String>(
                        initialValue: preset ?? _custom,
                        decoration: const InputDecoration(
                          labelText: 'Used in the address bar',
                          border: OutlineInputBorder(),
                        ),
                        items: [
                          for (final e in searchEngines)
                            DropdownMenuItem(
                              value: e.template,
                              child: Text(e.name),
                            ),
                          const DropdownMenuItem(
                            value: _custom,
                            child: Text('Custom'),
                          ),
                        ],
                        onChanged: (v) {
                          if (v == null || v == _custom) return;
                          _template.text = v;
                          db.setSetting('searchTemplate', v);
                        },
                      ),
                      const SizedBox(height: 12),
                      TextField(
                        controller: _template,
                        decoration: const InputDecoration(
                          labelText: 'Search URL (use %s for the query)',
                          border: OutlineInputBorder(),
                        ),
                        onSubmitted: (v) {
                          if (v.contains('%s')) {
                            db.setSetting('searchTemplate', v.trim());
                          }
                        },
                      ),
                    ],
                  ),
                ),
                if (ref.watch(speechInputProvider) != null)
                  const _Section(
                    icon: Icons.mic_none,
                    title: 'Voice commands',
                    child: VoiceSettings(),
                  ),
                _Section(
                  icon: Icons.home_outlined,
                  title: 'On startup and Home',
                  child: TextField(
                    controller: _home,
                    decoration: const InputDecoration(
                      labelText: 'Home page',
                      border: OutlineInputBorder(),
                      hintText: 'Empty: New Tab page',
                    ),
                    onSubmitted: (v) => db.setSetting('homeUrl', v.trim()),
                  ),
                ),
                _Section(
                  icon: Icons.key_outlined,
                  title: 'Passwords',
                  child: _PasswordSettings(settings: s),
                ),
                const _Section(
                  icon: Icons.tune,
                  title: 'Site permissions',
                  child: SitePermissionsSettings(),
                ),
                if (ref.watch(engineProvider).canCancelAllEcho)
                  _Section(
                    icon: Icons.headset_mic_outlined,
                    title: 'Calls',
                    child: SwitchListTile(
                      key: const ValueKey('cancel-all-echo'),
                      contentPadding: EdgeInsets.zero,
                      title: const Text(
                        'Cancel echo from all sound on this computer',
                      ),
                      subtitle: const Text(
                        'Keeps other apps and shared system audio out of '
                        'your microphone, not only the call itself. Your '
                        'voice is sent about 0.2 seconds later. Takes '
                        'effect when 6browser restarts.',
                      ),
                      value: s.cancelAllEcho,
                      onChanged: (v) => db.setSetting(
                        echoCancellationKey,
                        v ? 'all' : 'browser',
                      ),
                    ),
                  ),
                _Section(
                  icon: Icons.shield_outlined,
                  title: 'Privacy',
                  child: ListTile(
                    contentPadding: EdgeInsets.zero,
                    leading: const Icon(Icons.delete_sweep_outlined),
                    title: const Text('Clear browsing history'),
                    subtitle: const Text('Removes every visited page'),
                    trailing: const Icon(Icons.chevron_right),
                    onTap: () async {
                      await db.clearHistory();
                      if (context.mounted) {
                        ScaffoldMessenger.of(context).showSnackBar(
                          const SnackBar(content: Text('History cleared')),
                        );
                      }
                    },
                  ),
                ),
                if (_resetting) const LinearProgressIndicator(),
                _Section(
                  icon: Icons.restart_alt,
                  title: 'Factory reset',
                  child: ListTile(
                    contentPadding: EdgeInsets.zero,
                    leading: const Icon(Icons.delete_forever_outlined),
                    title: const Text('Reset everything'),
                    subtitle: const Text(
                      'Delete all browser data and restore default settings',
                    ),
                    trailing: const Icon(Icons.chevron_right),
                    onTap: _resetting ? null : _factoryReset,
                  ),
                ),
                _Section(
                  icon: Icons.info_outline,
                  title: 'About 6browser',
                  child: Row(
                    children: [
                      Image.asset('assets/logo.png', width: 48, height: 48),
                      const SizedBox(width: 16),
                      Expanded(
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: [
                            Text('6browser', style: title),
                            const SizedBox(height: 4),
                            Text(
                              '6browser is developed by 6arshid.',
                              style: TextStyle(color: muted),
                            ),
                            const SizedBox(height: 12),
                            Text(
                              'For suggestions and feedback, email:',
                              style: TextStyle(color: muted),
                            ),
                            const SelectableText('info@6arshid.com'),
                            const SizedBox(height: 12),
                            Text(
                              'To support the development of 6browser, visit:',
                              style: TextStyle(color: muted),
                            ),
                            const SelectableText('https://6arshid.com/donate/'),
                            const SizedBox(height: 8),
                            TextButton.icon(
                              onPressed: () {
                                ref
                                    .read(tabsProvider.notifier)
                                    .newTab(url: 'https://6arshid.com/donate/');
                                Navigator.of(context).pop();
                              },
                              icon: const Icon(Icons.favorite_outline),
                              label: const Text('Donate'),
                            ),
                          ],
                        ),
                      ),
                    ],
                  ),
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }
}

/// Offer to save, fill in, and the list of saved passwords.
class _PasswordSettings extends ConsumerWidget {
  const _PasswordSettings({required this.settings});

  final AppSettings settings;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final db = ref.read(databaseProvider);
    final store = ref.watch(passwordStoreProvider);
    if (!store.isAvailable) {
      return const Text(
        'Saving passwords is not available on this system yet.',
      );
    }
    final count = ref.watch(savedLoginsProvider).value?.length ?? 0;
    return Column(
      children: [
        SwitchListTile(
          contentPadding: EdgeInsets.zero,
          title: const Text('Offer to save passwords'),
          subtitle: const Text('After you sign in to a site'),
          value: settings.savePasswords,
          onChanged: (v) => db.setSetting('passwordsSave', '$v'),
        ),
        SwitchListTile(
          contentPadding: EdgeInsets.zero,
          title: const Text('Fill in saved passwords'),
          subtitle: const Text('When a sign-in page opens'),
          value: settings.fillPasswords,
          onChanged: (v) => db.setSetting('passwordsFill', '$v'),
        ),
        ListTile(
          contentPadding: EdgeInsets.zero,
          leading: const Icon(Icons.password_outlined),
          title: const Text('Saved passwords'),
          subtitle: Text(count == 1 ? '1 password' : '$count passwords'),
          trailing: const Icon(Icons.chevron_right),
          onTap: () => Navigator.of(context).push(
            MaterialPageRoute<void>(builder: (_) => const PasswordsPage()),
          ),
        ),
      ],
    );
  }
}

/// A titled card on the settings page.
class _Section extends StatelessWidget {
  const _Section({
    required this.icon,
    required this.title,
    required this.child,
  });

  final IconData icon;
  final String title;
  final Widget child;

  @override
  Widget build(BuildContext context) => Padding(
    padding: const EdgeInsets.only(top: 16),
    child: Card(
      child: Padding(
        padding: const EdgeInsets.fromLTRB(16, 14, 16, 16),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: [
            Row(
              children: [
                Icon(
                  icon,
                  size: 20,
                  color: Theme.of(context).colorScheme.primary,
                ),
                const SizedBox(width: 10),
                Text(title, style: Theme.of(context).textTheme.titleMedium),
              ],
            ),
            const SizedBox(height: 14),
            child,
          ],
        ),
      ),
    ),
  );
}
