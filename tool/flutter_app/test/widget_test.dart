import 'package:flutter_test/flutter_test.dart';
import 'package:trace_collector_app/csv_visualizer.dart';
import 'package:trace_collector_app/main.dart';

void main() {
  test('6-column full-duplex *.fd.csv parser handles U/D/B, -1 drops, and carry-forward', () {
    const fdCsv = 'time_ms,dir,speed,delay_ms,queue_capability,comment\n'
        '0,U,4,12,300,init_up\n'
        '0,D,8,10,400,init_down\n'
        '1,U,1,-1,,phys_drop\n'
        '1,U,3,12,,normal\n'
        '2000,U,2,15,200,peak\n'
        '5000,B,0,,,end\n';

    final summary = ParsedLinesV2Summary.parse(fdCsv);
    expect(summary.isWireless, isFalse);
    expect(summary.durationMs, 5000);
    expect(summary.initialUpQueuePkts, 300);
    expect(summary.initialDownQueuePkts, 400);
    expect(summary.upDropPackets, 1);
    expect(summary.downDropPackets, 0);
    expect(summary.minUpDelayMs, 12.0);
    expect(summary.maxUpDelayMs, 15.0);
    expect(summary.minDownDelayMs, 10.0);
  });

  test('17-column half-duplex *.hd.csv parser handles empty-cell carry-forward and dual queues', () {
    const hdCsv =
        'time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment\n'
        '0,WIFI6,HomeMesh,AP1_5G,5180,80,-48,34,0.04,0,ELASTIC,FIFO,,520,240,,solo (src=QBSS; eta_hd=0.86; dl_ref=410M; ul_ref=330M)\n'
        '3000,,,,,,,,0.78,1,ELASTIC,,,,,,roommate\n'
        '7500,WIFI5,,AP2_24G,2412,20,-61,20,0.42,2,BURSTY,,,160,120,ROAM_HOLD_35MS,roam\n'
        '11000,NR_TDD,CELL,PCI_308,3500,100,-82,18,0.30,4,ELASTIC,FQ,0.20,960,420,HARD_HO_FLUSH,5g\n'
        '15000,,,,,,,,,,,,,,,END,end\n';

    final summary = ParsedLinesV2Summary.parse(hdCsv);
    expect(summary.isWireless, isTrue);
    expect(summary.durationMs, 15000);
    expect(summary.initialDownQueuePkts, 520);
    expect(summary.initialUpQueuePkts, 240);
    expect(summary.handoverEventCount, 2);

    // Row 1 (t=3000) carries forward WIFI6, AP1_5G, 80MHz, -48dBm, 520/240 queues!
    final row3000 = summary.rows[1];
    expect(row3000.timeMs, 3000);
    expect(row3000.wirelessTech, 'WIFI6');
    expect(row3000.wirelessApId, 'AP1_5G');
    expect(row3000.wirelessBwMhz, 80);
    expect(row3000.wirelessRssiDbm, -48.0);
    expect(row3000.wirelessBgUsers, 1);
    expect(row3000.effectiveDownQueue, 520);
    expect(row3000.effectiveUpQueue, 240);

    // Row 3 (t=11000) switches to NR_TDD with FQ & TDD UL 0.20
    final row11000 = summary.rows[3];
    expect(row11000.wirelessTech, 'NR_TDD');
    expect(row11000.wirelessApQdisc, 'FQ');
    expect(row11000.wirelessTddUlRatio, closeTo(0.20, 1e-6));
    expect(row11000.effectiveDownQueue, 960);
    expect(row11000.effectiveUpQueue, 420);
  });

  testWidgets('TraceCollectorApp renders Live Studio & Clock Calibration controls',
      (WidgetTester tester) async {
    await tester.pumpWidget(const TraceCollectorApp());
    await tester.pump();
    expect(find.textContaining('Trace Studio'), findsOneWidget);
  });
}
