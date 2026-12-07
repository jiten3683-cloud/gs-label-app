import 'package:flutter_test/flutter_test.dart';
import 'package:gs_label_app/models/label_element.dart';

void main() {
  const ctx = LabelContext(
    grossStr: '548.6 g', tareStr: '0 g', netStr: '547.07 g', stoneStr: '1.53 g',
    metalStr: '545.54 g', serial: 'GS-1', dateStr: 'd', timeStr: 't',
    alignUnits: true,
  );

  test('weights right-aligned so the unit is in one column', () {
    final t = ctx.forText;
    expect(t.grossStr, ' 548.6 g');
    expect(t.stoneStr, '  1.53 g');
    expect(t.netStr,   '547.07 g');
  });

  test('text element padded, QR and barcode not', () {
    final text = LabelElement(type: ElType.text, text: 'Lw:{stone}').toJson(ctx);
    expect(text['text'], 'Lw:  1.53 g');
    final wt = LabelElement(type: ElType.weight, prefix: 'GW:', wtType: 1).toJson(ctx);
    expect(wt['text'], 'GW: 548.6 g');
    final qr = LabelElement(type: ElType.qr, data: '{gross},{stone}').toJson(ctx);
    expect(qr['data'], '548.6 g,1.53 g');
    final bar = LabelElement(type: ElType.bar, data: '{net}').toJson(ctx);
    expect(bar['data'], '547.07 g');
  });

  test('off = unchanged', () {
    const off = LabelContext(grossStr: '548.6 g', tareStr: '', netStr: '1 g',
        serial: '', dateStr: '', timeStr: '');
    expect(LabelElement(type: ElType.text, text: '{net}').toJson(off)['text'], '1 g');
  });
}
