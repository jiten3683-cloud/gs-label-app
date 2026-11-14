import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:provider/provider.dart';

import '../services/license_service.dart';

/// Settings → License: shows the licence on this phone and lets the user
/// verify it with the server or switch to another licence key.
class LicenseSettingsPage extends StatefulWidget {
  const LicenseSettingsPage({super.key});
  @override State<LicenseSettingsPage> createState() => _LicenseSettingsPageState();
}

class _LicenseSettingsPageState extends State<LicenseSettingsPage> {
  bool   _showKey   = false;
  bool   _busy      = false;
  String _expiry    = '';
  String _activated = '';

  LicenseService get _lic => context.read<LicenseService>();

  @override void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) => _load());
  }

  Future<void> _load() async {
    final e = await _lic.expiryDate();
    final a = await _lic.activatedOn();
    if (mounted) setState(() { _expiry = e; _activated = a; });
  }

  void _toast(String m) => ScaffoldMessenger.of(context)
      .showSnackBar(SnackBar(content: Text(m)));

  Future<void> _copy(String label, String v) async {
    await Clipboard.setData(ClipboardData(text: v));
    if (mounted) _toast('$label copied');
  }

  static String _mask(String k) {
    if (k.length <= 4) return '•' * k.length;
    return '${'•' * (k.length - 4)}${k.substring(k.length - 4)}';
  }

  static String _fmtDate(String iso) {
    final d = DateTime.tryParse(iso);
    if (d == null) return iso;
    String two(int n) => n.toString().padLeft(2, '0');
    return '${two(d.day)}-${two(d.month)}-${d.year} ${two(d.hour)}:${two(d.minute)}';
  }

  Future<void> _verify() async {
    setState(() => _busy = true);
    final err = await _lic.verifyOnline();
    await _load();
    if (!mounted) return;
    setState(() => _busy = false);
    if (err == null) {
      _toast('License is valid');
    } else if (err.startsWith(LicenseService.networkErrorPrefix)) {
      _toast(err.substring(LicenseService.networkErrorPrefix.length));
    } else {
      _toast(err);
    }
  }

  Future<void> _change() async {
    final keyCtrl  = TextEditingController(text: _lic.cachedLicenseKey);
    final wbCtrl   = TextEditingController(text: _lic.cachedWeighBridgeId);
    final codeCtrl = TextEditingController();
    String err = '';
    bool   working = false;

    await showDialog<void>(
      context: context,
      barrierDismissible: false,
      builder: (ctx) => StatefulBuilder(builder: (ctx, setD) {
        Future<void> submit() async {
          final key = keyCtrl.text.trim(), wb = wbCtrl.text.trim();
          final code = codeCtrl.text.trim();
          if (key.isEmpty || wb.isEmpty) {
            setD(() => err = 'License Key and WeighBridge ID are required');
            return;
          }
          if (code.isEmpty && !_lic.isDeviceBound) {
            setD(() => err = 'Activation Code is required for this device');
            return;
          }
          setD(() { working = true; err = ''; });
          // The current licence stays as it is unless the new one activates.
          final e = await _lic.activate(
              licenseKey: key, weighBridgeId: wb,
              activationCode: code.isEmpty ? null : code);
          if (!ctx.mounted) return;
          if (e == null) {
            Navigator.pop(ctx);
            await _load();
            if (mounted) { setState(() {}); _toast('License activated'); }
          } else {
            setD(() { working = false; err = e; });
          }
        }

        return AlertDialog(
          title: const Text('Change License'),
          content: SingleChildScrollView(
            child: Column(mainAxisSize: MainAxisSize.min, children: [
              TextField(controller: keyCtrl,
                  textCapitalization: TextCapitalization.characters,
                  decoration: const InputDecoration(labelText: 'License Key',
                      prefixIcon: Icon(Icons.key), border: OutlineInputBorder())),
              const SizedBox(height: 12),
              TextField(controller: wbCtrl,
                  textCapitalization: TextCapitalization.characters,
                  decoration: const InputDecoration(labelText: 'WeighBridge ID',
                      prefixIcon: Icon(Icons.badge_outlined), border: OutlineInputBorder())),
              const SizedBox(height: 12),
              TextField(controller: codeCtrl,
                  textCapitalization: TextCapitalization.characters,
                  decoration: InputDecoration(
                      labelText: 'Activation Code',
                      hintText: 'XXXX-XXXX-XXXX-XXXX',
                      helperMaxLines: 3,
                      helperText: _lic.isDeviceBound
                          ? 'Needed for a new License Key. Leave empty to re-activate the same key.'
                          : 'Get it from support with your Device ID.',
                      prefixIcon: const Icon(Icons.verified_user_outlined),
                      border: const OutlineInputBorder())),
              if (err.isNotEmpty) Padding(
                padding: const EdgeInsets.only(top: 12),
                child: Text(err, style: TextStyle(color: Theme.of(ctx).colorScheme.error)),
              ),
            ]),
          ),
          actions: [
            TextButton(onPressed: working ? null : () => Navigator.pop(ctx),
                child: const Text('CANCEL')),
            FilledButton(
              onPressed: working ? null : submit,
              child: working
                  ? const SizedBox(width: 18, height: 18,
                      child: CircularProgressIndicator(strokeWidth: 2))
                  : const Text('ACTIVATE'),
            ),
          ],
        );
      }),
    );
  }

  @override
  Widget build(BuildContext context) {
    final lic = context.watch<LicenseService>();
    final cs  = Theme.of(context).colorScheme;

    final (String status, Color color, IconData icon) = switch (lic.state) {
      LicenseState.activated    => ('Activated', Colors.green, Icons.verified),
      LicenseState.trial        => ('Trial — ${lic.trialDaysRemaining} day(s) left',
                                    Colors.orange, Icons.hourglass_bottom),
      LicenseState.trialExpired => ('Trial expired', cs.error, Icons.error_outline),
    };
    final key = lic.cachedLicenseKey;

    Widget row(String label, String value, {Widget? trailing}) => ListTile(
      dense: true,
      contentPadding: EdgeInsets.zero,
      title: Text(label, style: const TextStyle(fontSize: 12, color: Colors.grey)),
      subtitle: SelectableText(value.isEmpty ? '—' : value,
          style: const TextStyle(fontSize: 15, fontWeight: FontWeight.w600)),
      trailing: trailing,
    );

    return Scaffold(
      appBar: AppBar(title: const Text('License')),
      body: Center(child: ConstrainedBox(
        constraints: const BoxConstraints(maxWidth: 900),
        child: ListView(padding: const EdgeInsets.all(16), children: [
          Card(child: ListTile(
            leading: Icon(icon, color: color, size: 32),
            title: Text(status, style: TextStyle(fontWeight: FontWeight.bold, color: color)),
            subtitle: Text(_expiry.isNotEmpty ? 'Valid till: $_expiry' : 'JBC-GS-PRINTER'),
          )),
          const SizedBox(height: 12),
          Card(child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 8),
            child: Column(children: [
              row('License Key', _showKey ? key : _mask(key),
                  trailing: key.isEmpty ? null : Row(mainAxisSize: MainAxisSize.min, children: [
                    IconButton(
                      tooltip: _showKey ? 'Hide' : 'Show',
                      icon: Icon(_showKey ? Icons.visibility_off : Icons.visibility),
                      onPressed: () => setState(() => _showKey = !_showKey)),
                    IconButton(tooltip: 'Copy', icon: const Icon(Icons.copy),
                      onPressed: () => _copy('License Key', key)),
                  ])),
              row('WeighBridge ID', lic.cachedWeighBridgeId),
              row('Device ID', lic.deviceId,
                  trailing: IconButton(tooltip: 'Copy', icon: const Icon(Icons.copy),
                      onPressed: () => _copy('Device ID', lic.deviceId))),
              if (_activated.isNotEmpty) row('Activated on', _fmtDate(_activated)),
              if (_expiry.isNotEmpty)    row('Valid till', _expiry),
            ]),
          )),
          const SizedBox(height: 16),
          if (lic.isActivated) ...[
            OutlinedButton.icon(
              onPressed: _busy ? null : _verify,
              icon: _busy
                  ? const SizedBox(width: 18, height: 18,
                      child: CircularProgressIndicator(strokeWidth: 2))
                  : const Icon(Icons.cloud_done_outlined),
              label: const Text('Verify Now'),
              style: OutlinedButton.styleFrom(minimumSize: const Size.fromHeight(48)),
            ),
            const SizedBox(height: 12),
          ],
          FilledButton.icon(
            onPressed: _busy ? null : _change,
            icon: const Icon(Icons.vpn_key),
            label: Text(lic.isActivated ? 'Change License' : 'Activate License'),
            style: FilledButton.styleFrom(minimumSize: const Size.fromHeight(48)),
          ),
          const SizedBox(height: 12),
          const Text(
            'Send the Device ID to support to get an Activation Code for a new License Key.',
            style: TextStyle(fontSize: 12, color: Colors.grey),
            textAlign: TextAlign.center,
          ),
        ]),
      )),
    );
  }
}
