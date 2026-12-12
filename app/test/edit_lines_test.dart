import 'package:flutter_test/flutter_test.dart';
import 'package:gs_label_app/models/label_element.dart';

void main() {
  const ctx = LabelContext(
    netStr: '12.345 g', grossStr: '12.500 g', tareStr: '0.155 g',
    serial: 'GS-00007', dateStr: '12-12-2026', timeStr: '10:30',
    product: 'Ring', purity: '22K', shopName: 'Prakash Traders',
  );

  test('editable line shows static fields, keeps live tokens', () {
    expect(editableLineText('{product} {purity}', ctx), 'Ring 22K');
    expect(editableLineText('{shop}', ctx), 'Prakash Traders');
    expect(editableLineText('{product} N:{net}', ctx), 'Ring N:{net}');
  });

  test('edited text prints, live token still filled and sent as tpl', () {
    final el = LabelElement(type: ElType.text,
        text: editableLineText('{product} N:{net}', ctx).replaceFirst('Ring', 'Ladies Ring'),
        editable: true);
    final j = el.toJson(ctx);
    expect(j['text'], 'Ladies Ring N:12.345 g');
    expect(j['tpl'], 'Ladies Ring N:{net}');
  });

  test('edited static line has no tpl (ESP32 reprints it as is)', () {
    final j = LabelElement(type: ElType.text, text: 'Antique Necklace').toJson(ctx);
    expect(j['text'], 'Antique Necklace');
    expect(j.containsKey('tpl'), isFalse);
  });
}
