import 'package:flutter_test/flutter_test.dart';
import 'package:trace_collector_app/main.dart';

void main() {
  testWidgets('TraceCollectorApp smoke test', (WidgetTester tester) async {
    await tester.pumpWidget(const TraceCollectorApp());
    expect(find.textContaining('Trace Server'), findsOneWidget);
  });
}
