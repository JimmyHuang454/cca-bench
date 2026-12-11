// Interactive visualizer & semantic slot parser for Lines v2 CSV traces.
// Transforms compact unitless CSV rows (where empty cells carry forward previous state
// and `delay == -1` encodes packet drop slots) into:
//   1. A 6-card physical channel health scorecard (with automatic Mbps & KB/MB conversions)
//   2. A dual-track timeline overview chart (capacity envelope + delay & drop-slot markers)
//   3. A color-coded semantic slot table with filter chips (All / Drops -1 / Multi-Batch / Outage & Queue)
//      and a toggle to inspect the raw CSV text.

import 'dart:math' as math;
import 'package:flutter/material.dart';

enum SlotRowFilter { all, dropsOnly, multiBatchOrDelayJump, outageOrQueue }

class ParsedSlotRow {
  final int rowIndex;
  final int timeMs;
  final int batchIndexInMs;
  final int totalBatchesInMs;

  final double? explicitUpCap;
  final double effectiveUpCap;
  final double? explicitDownCap;
  final double effectiveDownCap;

  final double? explicitUpDelay; // -1 = drop
  final double effectiveUpDelay;
  final double upDelayDelta;
  final bool isUpDrop;

  final double? explicitDownDelay; // -1 = drop
  final double effectiveDownDelay;
  final double downDelayDelta;
  final bool isDownDrop;

  final int? explicitUpQueue;
  final int effectiveUpQueue;
  final int? explicitDownQueue;
  final int effectiveDownQueue;

  final String comment;
  final bool isEndRow;
  // Wireless-native fields (populated for datasets/wireless/*.hd.csv)
  final String wirelessTech;
  final String wirelessApId;
  final int wirelessFreqMhz;
  final int wirelessBwMhz;
  final double wirelessRssiDbm;
  final double wirelessSinrDb;
  final double wirelessBusyLoad;
  final int wirelessBgUsers;
  final String wirelessBgMode;
  final String wirelessApQdisc;
  final double wirelessTddUlRatio;
  final String wirelessEvent;
  final String wirelessRawComment;

  const ParsedSlotRow({
    required this.rowIndex,
    required this.timeMs,
    required this.batchIndexInMs,
    required this.totalBatchesInMs,
    required this.explicitUpCap,
    required this.effectiveUpCap,
    required this.explicitDownCap,
    required this.effectiveDownCap,
    required this.explicitUpDelay,
    required this.effectiveUpDelay,
    required this.upDelayDelta,
    required this.isUpDrop,
    required this.explicitDownDelay,
    required this.effectiveDownDelay,
    required this.downDelayDelta,
    required this.isDownDrop,
    required this.explicitUpQueue,
    required this.effectiveUpQueue,
    required this.explicitDownQueue,
    required this.effectiveDownQueue,
    required this.comment,
    required this.isEndRow,
    this.wirelessTech = '',
    this.wirelessApId = '',
    this.wirelessFreqMhz = 0,
    this.wirelessBwMhz = 0,
    this.wirelessRssiDbm = -65.0,
    this.wirelessSinrDb = 25.0,
    this.wirelessBusyLoad = 0.0,
    this.wirelessBgUsers = 0,
    this.wirelessBgMode = '',
    this.wirelessApQdisc = '',
    this.wirelessTddUlRatio = 0.0,
    this.wirelessEvent = '',
    this.wirelessRawComment = '',
  });

  bool get hasDrop => isUpDrop || isDownDrop;
  bool get isMultiBatch => totalBatchesInMs > 1;
  bool get hasDelayJump =>
      upDelayDelta.abs() >= 0.5 || downDelayDelta.abs() >= 0.5;
  bool get hasQueueChange =>
      (rowIndex > 1 && (explicitUpQueue != null || explicitDownQueue != null));
  bool get isOutage =>
      !isEndRow &&
      !hasDrop &&
      (effectiveUpCap == 0.0 || effectiveDownCap == 0.0);
}

class ParsedLinesV2Summary {
  final bool isWireless;
  final List<ParsedSlotRow> rows;
  final int durationMs;
  final double avgUpPktsPerMs;
  final double avgDownPktsPerMs;
  final double minUpDelayMs;
  final double maxUpDelayMs;
  final double minDownDelayMs;
  final double maxDownDelayMs;
  final int initialUpQueuePkts;
  final int initialDownQueuePkts;
  final int upDropPackets;
  final int downDropPackets;
  final int multiBatchRowCount;
  final int outageOrQueueRowCount;
  // Wireless-specific summary fields
  final double minRssiDbm;
  final double maxRssiDbm;
  final double avgBusyLoad;
  final int handoverEventCount;

  const ParsedLinesV2Summary({
    this.isWireless = false,
    required this.rows,
    required this.durationMs,
    required this.avgUpPktsPerMs,
    required this.avgDownPktsPerMs,
    required this.minUpDelayMs,
    required this.maxUpDelayMs,
    required this.minDownDelayMs,
    required this.maxDownDelayMs,
    required this.initialUpQueuePkts,
    required this.initialDownQueuePkts,
    required this.upDropPackets,
    required this.downDropPackets,
    required this.multiBatchRowCount,
    required this.outageOrQueueRowCount,
    this.minRssiDbm = -65.0,
    this.maxRssiDbm = -65.0,
    this.avgBusyLoad = 0.0,
    this.handoverEventCount = 0,
  });

  static List<String> _splitCsvLine(String line) {
    final out = <String>[];
    final sb = StringBuffer();
    var inQuotes = false;
    for (var i = 0; i < line.length; i++) {
      final ch = line[i];
      if (inQuotes) {
        if (ch == '"') {
          if (i + 1 < line.length && line[i + 1] == '"') {
            sb.write('"');
            i++;
          } else {
            inQuotes = false;
          }
        } else {
          sb.write(ch);
        }
      } else {
        if (ch == '"') {
          inQuotes = true;
        } else if (ch == ',') {
          out.add(sb.toString());
          sb.clear();
        } else {
          sb.write(ch);
        }
      }
    }
    out.add(sb.toString());
    return out;
  }

  static ParsedLinesV2Summary parse(String csvText) {
    final rawLines = csvText
        .split(RegExp(r'\r?\n'))
        .map((l) => l.trim())
        .where((l) => l.isNotEmpty && !l.startsWith('#'))
        .toList();

    if (rawLines.length < 2) {
      return const ParsedLinesV2Summary(
        rows: [],
        durationMs: 0,
        avgUpPktsPerMs: 0,
        avgDownPktsPerMs: 0,
        minUpDelayMs: 10,
        maxUpDelayMs: 10,
        minDownDelayMs: 10,
        maxDownDelayMs: 10,
        initialUpQueuePkts: 400,
        initialDownQueuePkts: 400,
        upDropPackets: 0,
        downDropPackets: 0,
        multiBatchRowCount: 0,
        outageOrQueueRowCount: 0,
      );
    }

    final header =
        _splitCsvLine(rawLines.first).map((s) => s.trim().toLowerCase()).toList();
    final isWirelessFormat =
        header.contains('rssi_dbm') && header.contains('ap_id');
    if (isWirelessFormat) {
      return _parseWirelessFormat(header, rawLines);
    }
    final is6ColFdFormat = header.contains('dir') &&
        (header.contains('speed') || header.contains('delay_ms'));
    if (is6ColFdFormat) {
      return _parse6ColFdFormat(header, rawLines);
    }
    final tIdx = header.indexOf('time');
    final capIdx = header.indexOf('cap');
    final upCapIdx = header.indexOf('up_cap');
    final downCapIdx = header.indexOf('down_cap');
    final dIdx = header.indexOf('delay');
    final upDIdx = header.indexOf('up_delay');
    final downDIdx = header.indexOf('down_delay');
    final qIdx = header.indexOf('queue');
    final upQIdx = header.indexOf('up_queue');
    final downQIdx = header.indexOf('down_queue');
    final cmtIdx = header.indexOf('comment');

    String cell(List<String> fields, int idx) =>
        (idx >= 0 && idx < fields.length) ? fields[idx].trim() : '';

    // First pass: count how many rows share each timestamp `t`
    final msCounts = <int, int>{};
    final rowFields = <List<String>>[];
    for (var i = 1; i < rawLines.length; i++) {
      final f = _splitCsvLine(rawLines[i]);
      rowFields.add(f);
      final t = int.tryParse(cell(f, tIdx)) ?? 0;
      msCounts[t] = (msCounts[t] ?? 0) + 1;
    }

    var lastUpCap = 0.0;
    var lastDownCap = 0.0;
    var lastUpDelay = 10.0;
    var lastDownDelay = 10.0;
    var lastUpQueue = 400;
    var lastDownQueue = 400;
    var initUpQ = 400;
    var initDownQ = 400;
    var gotInitUpQ = false;
    var gotInitDownQ = false;

    var minUpD = double.infinity;
    var maxUpD = 0.0;
    var minDownD = double.infinity;
    var maxDownD = 0.0;
    var upDropPkts = 0;
    var downDropPkts = 0;

    final msSeenSoFar = <int, int>{};
    final parsedRows = <ParsedSlotRow>[];
    var prevT = -1;

    for (var i = 0; i < rowFields.length; i++) {
      final f = rowFields[i];
      final t = int.tryParse(cell(f, tIdx)) ?? 0;
      final sameTick = (t == prevT);
      final batchIdx = (msSeenSoFar[t] ?? 0) + 1;
      msSeenSoFar[t] = batchIdx;
      final totalInMs = msCounts[t] ?? 1;

      final cCap = cell(f, capIdx);
      final uCapS = cell(f, upCapIdx).isNotEmpty ? cell(f, upCapIdx) : cCap;
      final dCapS = cell(f, downCapIdx).isNotEmpty ? cell(f, downCapIdx) : cCap;

      final cDelay = cell(f, dIdx);
      final uDelayS = cell(f, upDIdx).isNotEmpty ? cell(f, upDIdx) : cDelay;
      final dDelayS = cell(f, downDIdx).isNotEmpty ? cell(f, downDIdx) : cDelay;

      final cQueue = cell(f, qIdx);
      final uQueueS = cell(f, upQIdx).isNotEmpty ? cell(f, upQIdx) : cQueue;
      final dQueueS = cell(f, downQIdx).isNotEmpty ? cell(f, downQIdx) : cQueue;
      final comment = cell(f, cmtIdx);

      final expUpCap = uCapS.isNotEmpty ? double.tryParse(uCapS) : null;
      final expDownCap = dCapS.isNotEmpty ? double.tryParse(dCapS) : null;

      final expUpDelay = uDelayS.isNotEmpty ? double.tryParse(uDelayS) : null;
      final expDownDelay = dDelayS.isNotEmpty ? double.tryParse(dDelayS) : null;

      final expUpQ = uQueueS.isNotEmpty ? int.tryParse(uQueueS) : null;
      final expDownQ = dQueueS.isNotEmpty ? int.tryParse(dQueueS) : null;

      if (expUpQ != null) {
        lastUpQueue = expUpQ;
        if (!gotInitUpQ) {
          initUpQ = expUpQ;
          gotInitUpQ = true;
        }
      }
      if (expDownQ != null) {
        lastDownQueue = expDownQ;
        if (!gotInitDownQ) {
          initDownQ = expDownQ;
          gotInitDownQ = true;
        }
      }

      final isUpDrop = expUpDelay != null && expUpDelay < 0;
      final isDownDrop = expDownDelay != null && expDownDelay < 0;

      final prevUpD = lastUpDelay;
      final prevDownD = lastDownDelay;
      if (expUpDelay != null && expUpDelay >= 0) {
        lastUpDelay = expUpDelay;
      }
      if (expDownDelay != null && expDownDelay >= 0) {
        lastDownDelay = expDownDelay;
      }
      final upDelayDelta =
          (i > 0 && !isUpDrop && expUpDelay != null) ? (lastUpDelay - prevUpD) : 0.0;
      final downDelayDelta = (i > 0 && !isDownDrop && expDownDelay != null)
          ? (lastDownDelay - prevDownD)
          : 0.0;

      minUpD = math.min(minUpD, lastUpDelay);
      maxUpD = math.max(maxUpD, lastUpDelay);
      minDownD = math.min(minDownD, lastDownDelay);
      maxDownD = math.max(maxDownD, lastDownDelay);

      final double effUpCap;
      if (expUpCap != null) {
        effUpCap = expUpCap;
        if (!isUpDrop) {
          lastUpCap = sameTick ? (lastUpCap + expUpCap) : expUpCap;
        }
      } else {
        effUpCap = sameTick ? 0.0 : lastUpCap;
      }

      final double effDownCap;
      if (expDownCap != null) {
        effDownCap = expDownCap;
        if (!isDownDrop) {
          lastDownCap = sameTick ? (lastDownCap + expDownCap) : expDownCap;
        }
      } else {
        effDownCap = sameTick ? 0.0 : lastDownCap;
      }

      if (isUpDrop && effUpCap > 0) {
        upDropPkts += effUpCap.round();
      }
      if (isDownDrop && effDownCap > 0) {
        downDropPkts += effDownCap.round();
      }

      final isEndRow =
          (i == rowFields.length - 1) && effUpCap == 0.0 && effDownCap == 0.0;

      parsedRows.add(
        ParsedSlotRow(
          rowIndex: i + 1,
          timeMs: t,
          batchIndexInMs: batchIdx,
          totalBatchesInMs: totalInMs,
          explicitUpCap: expUpCap,
          effectiveUpCap: effUpCap,
          explicitDownCap: expDownCap,
          effectiveDownCap: effDownCap,
          explicitUpDelay: expUpDelay,
          effectiveUpDelay: lastUpDelay,
          upDelayDelta: upDelayDelta,
          isUpDrop: isUpDrop,
          explicitDownDelay: expDownDelay,
          effectiveDownDelay: lastDownDelay,
          downDelayDelta: downDelayDelta,
          isDownDrop: isDownDrop,
          explicitUpQueue: expUpQ,
          effectiveUpQueue: lastUpQueue,
          explicitDownQueue: expDownQ,
          effectiveDownQueue: lastDownQueue,
          comment: comment,
          isEndRow: isEndRow,
        ),
      );
      prevT = t;
    }

    // Time-weighted capacity integral across millisecond intervals
    final durationMs = parsedRows.isNotEmpty ? parsedRows.last.timeMs : 0;
    var upCapIntegral = 0.0;
    var downCapIntegral = 0.0;

    // Group rows by timestamp to integrate piecewise
    final byTime = <int, List<ParsedSlotRow>>{};
    for (final r in parsedRows) {
      byTime.putIfAbsent(r.timeMs, () => []).add(r);
    }
    final times = byTime.keys.toList()..sort();
    var steadyUp = 0.0;
    var steadyDown = 0.0;
    for (var i = 0; i < times.length; i++) {
      final t = times[i];
      if (t >= durationMs) break;
      final nextT = (i + 1 < times.length)
          ? math.min(times[i + 1], durationMs)
          : durationMs;
      final list = byTime[t]!;
      var exactUp = 0.0;
      var exactDown = 0.0;
      var hasExplicitUpNormal = false;
      var hasExplicitDownNormal = false;
      for (final r in list) {
        if (!r.isUpDrop && r.explicitUpCap != null) {
          exactUp += r.explicitUpCap!;
          hasExplicitUpNormal = true;
        }
        if (!r.isDownDrop && r.explicitDownCap != null) {
          exactDown += r.explicitDownCap!;
          hasExplicitDownNormal = true;
        }
      }
      if (hasExplicitUpNormal) steadyUp = exactUp;
      if (hasExplicitDownNormal) steadyDown = exactDown;

      final span = math.max(0, nextT - t);
      if (span > 0) {
        upCapIntegral += steadyUp * span;
        downCapIntegral += steadyDown * span;
      }
    }

    final avgUp = durationMs > 0 ? (upCapIntegral / durationMs) : 0.0;
    final avgDown = durationMs > 0 ? (downCapIntegral / durationMs) : 0.0;
    final multiCount =
        parsedRows.where((r) => r.isMultiBatch || r.hasDelayJump).length;
    final outageCount =
        parsedRows.where((r) => r.isOutage || r.hasQueueChange).length;

    return ParsedLinesV2Summary(
      rows: parsedRows,
      durationMs: durationMs,
      avgUpPktsPerMs: avgUp,
      avgDownPktsPerMs: avgDown,
      minUpDelayMs: minUpD.isFinite ? minUpD : 10.0,
      maxUpDelayMs: maxUpD > 0 ? maxUpD : 10.0,
      minDownDelayMs: minDownD.isFinite ? minDownD : 10.0,
      maxDownDelayMs: maxDownD > 0 ? maxDownD : 10.0,
      initialUpQueuePkts: initUpQ,
      initialDownQueuePkts: initDownQ,
      upDropPackets: upDropPkts,
      downDropPackets: downDropPkts,
      multiBatchRowCount: multiCount,
      outageOrQueueRowCount: outageCount,
    );
  }

  /// Parse standard 6-column Full-Duplex `*.fd.csv` (`time_ms,dir,speed,delay_ms,queue_capability,comment`).
  static ParsedLinesV2Summary _parse6ColFdFormat(
    List<String> header,
    List<String> rawLines,
  ) {
    final tIdx = header.contains('time_ms')
        ? header.indexOf('time_ms')
        : header.indexOf('time');
    final dirIdx = header.indexOf('dir');
    final spdIdx = header.indexOf('speed');
    final dIdx = header.contains('delay_ms')
        ? header.indexOf('delay_ms')
        : header.indexOf('delay');
    final qIdx = header.contains('queue_capability')
        ? header.indexOf('queue_capability')
        : header.indexOf('queue');
    final cmtIdx = header.indexOf('comment');

    String cell(List<String> f, int idx) =>
        (idx >= 0 && idx < f.length) ? f[idx].trim() : '';

    final msCounts = <int, int>{};
    final rowFields = <List<String>>[];
    for (var i = 1; i < rawLines.length; i++) {
      final f = _splitCsvLine(rawLines[i]);
      rowFields.add(f);
      final t = int.tryParse(cell(f, tIdx)) ?? 0;
      msCounts[t] = (msCounts[t] ?? 0) + 1;
    }

    var lastUpCap = 0.0;
    var lastDownCap = 0.0;
    var lastUpDelay = 10.0;
    var lastDownDelay = 10.0;
    var lastUpQueue = 400;
    var lastDownQueue = 400;
    var initUpQ = 400;
    var initDownQ = 400;
    var gotInitUpQ = false;
    var gotInitDownQ = false;
    var minUpD = double.infinity;
    var maxUpD = 0.0;
    var minDownD = double.infinity;
    var maxDownD = 0.0;
    var upDropPkts = 0;
    var downDropPkts = 0;

    final msSeenSoFar = <int, int>{};
    final parsedRows = <ParsedSlotRow>[];
    var prevUpT = -1;
    var prevDownT = -1;

    for (var i = 0; i < rowFields.length; i++) {
      final f = rowFields[i];
      final t = int.tryParse(cell(f, tIdx)) ?? 0;
      final dir = cell(f, dirIdx).toUpperCase();
      final isU = dir == 'U' || dir == 'B';
      final isD = dir == 'D' || dir == 'B';
      final batchIdx = (msSeenSoFar[t] ?? 0) + 1;
      msSeenSoFar[t] = batchIdx;
      final totalInMs = msCounts[t] ?? 1;

      final spdS = cell(f, spdIdx);
      final dS = cell(f, dIdx);
      final qS = cell(f, qIdx);
      final comment = cell(f, cmtIdx);

      final expSpd = spdS.isNotEmpty ? double.tryParse(spdS) : null;
      final expD = dS.isNotEmpty ? double.tryParse(dS) : null;
      final expQ = qS.isNotEmpty ? int.tryParse(qS) : null;

      final expUpCap = isU ? expSpd : null;
      final expDownCap = isD ? expSpd : null;
      final expUpDelay = isU ? expD : null;
      final expDownDelay = isD ? expD : null;
      final expUpQ = isU ? expQ : null;
      final expDownQ = isD ? expQ : null;

      if (expUpQ != null) {
        lastUpQueue = expUpQ;
        if (!gotInitUpQ) {
          initUpQ = expUpQ;
          gotInitUpQ = true;
        }
      }
      if (expDownQ != null) {
        lastDownQueue = expDownQ;
        if (!gotInitDownQ) {
          initDownQ = expDownQ;
          gotInitDownQ = true;
        }
      }

      final isUpDrop = expUpDelay != null && expUpDelay < 0;
      final isDownDrop = expDownDelay != null && expDownDelay < 0;

      final prevUpD = lastUpDelay;
      final prevDownD = lastDownDelay;
      if (expUpDelay != null && expUpDelay >= 0) lastUpDelay = expUpDelay;
      if (expDownDelay != null && expDownDelay >= 0) lastDownDelay = expDownDelay;

      final upDelayDelta =
          (i > 0 && !isUpDrop && expUpDelay != null) ? (lastUpDelay - prevUpD) : 0.0;
      final downDelayDelta = (i > 0 && !isDownDrop && expDownDelay != null)
          ? (lastDownDelay - prevDownD)
          : 0.0;

      if (isU && !isUpDrop) {
        minUpD = math.min(minUpD, lastUpDelay);
        maxUpD = math.max(maxUpD, lastUpDelay);
      }
      if (isD && !isDownDrop) {
        minDownD = math.min(minDownD, lastDownDelay);
        maxDownD = math.max(maxDownD, lastDownDelay);
      }

      final sameUpTick = (t == prevUpT);
      final sameDownTick = (t == prevDownT);
      final double effUpCap;
      if (expUpCap != null) {
        effUpCap = expUpCap;
        if (!isUpDrop) {
          lastUpCap = sameUpTick ? (lastUpCap + expUpCap) : expUpCap;
        }
      } else {
        effUpCap = lastUpCap;
      }

      final double effDownCap;
      if (expDownCap != null) {
        effDownCap = expDownCap;
        if (!isDownDrop) {
          lastDownCap = sameDownTick ? (lastDownCap + expDownCap) : expDownCap;
        }
      } else {
        effDownCap = lastDownCap;
      }

      if (isUpDrop && effUpCap > 0) upDropPkts += effUpCap.round();
      if (isDownDrop && effDownCap > 0) downDropPkts += effDownCap.round();

      final isEndRow =
          (i == rowFields.length - 1) && dir == 'B' && expSpd == 0.0;

      parsedRows.add(
        ParsedSlotRow(
          rowIndex: i + 1,
          timeMs: t,
          batchIndexInMs: batchIdx,
          totalBatchesInMs: totalInMs,
          explicitUpCap: expUpCap,
          effectiveUpCap: effUpCap,
          explicitDownCap: expDownCap,
          effectiveDownCap: effDownCap,
          explicitUpDelay: expUpDelay,
          effectiveUpDelay: lastUpDelay,
          upDelayDelta: upDelayDelta,
          isUpDrop: isUpDrop,
          explicitDownDelay: expDownDelay,
          effectiveDownDelay: lastDownDelay,
          downDelayDelta: downDelayDelta,
          isDownDrop: isDownDrop,
          explicitUpQueue: expUpQ,
          effectiveUpQueue: lastUpQueue,
          explicitDownQueue: expDownQ,
          effectiveDownQueue: lastDownQueue,
          comment: '[$dir]${comment.isNotEmpty ? " $comment" : ""}',
          isEndRow: isEndRow,
        ),
      );
      if (isU) prevUpT = t;
      if (isD) prevDownT = t;
    }

    final durationMs = parsedRows.isNotEmpty ? parsedRows.last.timeMs : 0;
    final byTime = <int, List<ParsedSlotRow>>{};
    for (final r in parsedRows) {
      byTime.putIfAbsent(r.timeMs, () => []).add(r);
    }
    final times = byTime.keys.toList()..sort();
    var steadyUp = 0.0;
    var steadyDown = 0.0;
    var upCapIntegral = 0.0;
    var downCapIntegral = 0.0;
    for (var i = 0; i < times.length; i++) {
      final t = times[i];
      if (t >= durationMs) break;
      final nextT = (i + 1 < times.length)
          ? math.min(times[i + 1], durationMs)
          : durationMs;
      var exactUp = 0.0;
      var exactDown = 0.0;
      var hasU = false;
      var hasD = false;
      for (final r in byTime[t]!) {
        if (!r.isUpDrop && r.explicitUpCap != null) {
          exactUp += r.explicitUpCap!;
          hasU = true;
        }
        if (!r.isDownDrop && r.explicitDownCap != null) {
          exactDown += r.explicitDownCap!;
          hasD = true;
        }
      }
      if (hasU) steadyUp = exactUp;
      if (hasD) steadyDown = exactDown;
      final span = math.max(0, nextT - t);
      upCapIntegral += steadyUp * span;
      downCapIntegral += steadyDown * span;
    }

    final avgUp = durationMs > 0 ? (upCapIntegral / durationMs) : 0.0;
    final avgDown = durationMs > 0 ? (downCapIntegral / durationMs) : 0.0;
    final multiCount =
        parsedRows.where((r) => r.isMultiBatch || r.hasDelayJump).length;
    final outageCount =
        parsedRows.where((r) => r.isOutage || r.hasQueueChange).length;

    return ParsedLinesV2Summary(
      rows: parsedRows,
      durationMs: durationMs,
      avgUpPktsPerMs: avgUp,
      avgDownPktsPerMs: avgDown,
      minUpDelayMs: minUpD.isFinite ? minUpD : 10.0,
      maxUpDelayMs: maxUpD > 0 ? maxUpD : 10.0,
      minDownDelayMs: minDownD.isFinite ? minDownD : 10.0,
      maxDownDelayMs: maxDownD > 0 ? maxDownD : 10.0,
      initialUpQueuePkts: initUpQ,
      initialDownQueuePkts: initDownQ,
      upDropPackets: upDropPkts,
      downDropPackets: downDropPkts,
      multiBatchRowCount: multiCount,
      outageOrQueueRowCount: outageCount,
    );
  }

  /// Parse 17-column Half-Duplex Wireless CSV (`*.hd.csv`) or legacy 14-column wireless CSV
  /// with full empty-cell carry-forward into the unified visualizer model.
  static ParsedLinesV2Summary _parseWirelessFormat(
    List<String> header,
    List<String> rawLines,
  ) {
    final tIdx = header.contains('time_ms')
        ? header.indexOf('time_ms')
        : header.indexOf('time');
    final techIdx = header.indexOf('tech');
    final apIdx = header.indexOf('ap_id');
    final freqIdx = header.indexOf('freq_mhz');
    final bwIdx = header.indexOf('bw_mhz');
    final rssiIdx = header.indexOf('rssi_dbm');
    final sinrIdx = header.indexOf('sinr_db');
    final txIdx = header.indexOf('tx_phy_mbps');
    final rxIdx = header.indexOf('rx_phy_mbps');
    final busyIdx = header.indexOf('busy_load');
    final usersIdx = header.indexOf('bg_users');
    final modeIdx = header.indexOf('bg_mode');
    final qdiscIdx = header.indexOf('ap_qdisc');
    final tddIdx = header.indexOf('tdd_ul_ratio');
    final apQIdx = header.indexOf('ap_queue_pkts');
    final staQIdx = header.indexOf('sta_queue_pkts');
    final evIdx = header.indexOf('event');
    final cmtIdx = header.indexOf('comment');

    String cell(List<String> f, int idx) =>
        (idx >= 0 && idx < f.length) ? f[idx].trim() : '';

    final parsedRows = <ParsedSlotRow>[];
    var curTech = 'WIFI6';
    var curApId = 'AP0';
    var curFreq = 5180;
    var curBw = 80;
    var curRssi = -60.0;
    var curSinr = 25.0;
    var curBusy = 0.05;
    var curUsers = 0;
    var curBgMode = 'ELASTIC';
    var curQdisc = 'FIFO';
    var curTdd = 0.0;
    var curApQ = 520;
    var curStaQ = 240;

    var initApQ = 520;
    var initStaQ = 240;
    var upSum = 0.0;
    var downSum = 0.0;
    var busySum = 0.0;
    var minRssi = double.infinity;
    var maxRssi = -double.infinity;
    var hoCount = 0;
    var activeCount = 0;

    for (var i = 1; i < rawLines.length; i++) {
      final f = _splitCsvLine(rawLines[i]);
      final t = int.tryParse(cell(f, tIdx)) ?? 0;
      final ev = cell(f, evIdx);
      final rawCmt = cell(f, cmtIdx);
      final isEnd = ev.toUpperCase() == 'END';

      if (!isEnd) {
        final sTech = cell(f, techIdx);
        if (sTech.isNotEmpty) curTech = sTech.toUpperCase();
        final sAp = cell(f, apIdx);
        if (sAp.isNotEmpty) curApId = sAp;
        final sFreq = cell(f, freqIdx);
        if (sFreq.isNotEmpty) curFreq = int.tryParse(sFreq) ?? curFreq;
        final sBw = cell(f, bwIdx);
        if (sBw.isNotEmpty) {
          curBw = int.tryParse(sBw) ?? curBw;
        } else if (bwIdx < 0) {
          curBw = curFreq >= 4900 ? 80 : 20;
        }
        final sRssi = cell(f, rssiIdx);
        if (sRssi.isNotEmpty) curRssi = double.tryParse(sRssi) ?? curRssi;
        final sSinr = cell(f, sinrIdx);
        if (sSinr.isNotEmpty) curSinr = double.tryParse(sSinr) ?? curSinr;
        final sBusy = cell(f, busyIdx);
        if (sBusy.isNotEmpty) curBusy = double.tryParse(sBusy) ?? curBusy;
        final sUsers = cell(f, usersIdx);
        if (sUsers.isNotEmpty) curUsers = int.tryParse(sUsers) ?? curUsers;
        final sMode = cell(f, modeIdx);
        if (sMode.isNotEmpty) curBgMode = sMode.toUpperCase();
        final sQdisc = cell(f, qdiscIdx);
        if (sQdisc.isNotEmpty) curQdisc = sQdisc.toUpperCase();
        final sTdd = cell(f, tddIdx);
        if (sTdd.isNotEmpty) {
          curTdd = double.tryParse(sTdd) ?? curTdd;
        } else if (curTech.startsWith('WIFI')) {
          curTdd = 0.0;
        }
      }

      final expApQ = cell(f, apQIdx).isNotEmpty ? int.tryParse(cell(f, apQIdx)) : null;
      final expStaQ = cell(f, staQIdx).isNotEmpty ? int.tryParse(cell(f, staQIdx)) : null;
      if (!isEnd) {
        if (expApQ != null && expApQ > 0) curApQ = expApQ;
        if (expStaQ != null && expStaQ > 0) {
          curStaQ = expStaQ;
        } else if (staQIdx < 0 && expApQ != null && expApQ > 0) {
          curStaQ = math.max(64, expApQ ~/ 2);
        }
      }
      if (i == 1) {
        initApQ = curApQ;
        initStaQ = curStaQ;
      }

      // Estimate or parse PHY capacity (Mbps)
      double rxMbps = double.tryParse(cell(f, rxIdx)) ?? 0.0;
      double txMbps = double.tryParse(cell(f, txIdx)) ?? 0.0;
      if (rxMbps <= 0 && !isEnd) {
        final dlRefM = RegExp(r'dl_ref=(\d+(?:\.\d+)?)').firstMatch(rawCmt);
        final ulRefM = RegExp(r'ul_ref=(\d+(?:\.\d+)?)').firstMatch(rawCmt);
        if (dlRefM != null) {
          rxMbps = double.tryParse(dlRefM.group(1)!) ?? 0.0;
        }
        if (ulRefM != null) {
          txMbps = double.tryParse(ulRefM.group(1)!) ?? 0.0;
        }
        if (rxMbps <= 0) {
          if (curTech.startsWith('WIFI')) {
            final stdF = curTech == 'WIFI4'
                ? 0.55
                : (curTech == 'WIFI5' ? 0.80 : (curTech == 'WIFI7' ? 1.15 : 1.0));
            final bwF = (curBw / 80.0).clamp(0.20, 2.0);
            final effSnr = math.min(curSinr, curRssi + 95.0);
            final snrN = ((effSnr - 2.0) / 33.0).clamp(0.05, 1.08);
            rxMbps = 410.0 * stdF * bwF * math.pow(snrN, 1.15);
            txMbps = txMbps > 0 ? txMbps : rxMbps * 0.80;
          } else {
            final linSinr = math.pow(10.0, curSinr.clamp(-5.0, 35.0) / 10.0);
            final se = (0.95 * (math.log(1.0 + linSinr) / math.ln2)).clamp(0.35, 7.2);
            final solo = math.max(8.0, curBw * 0.85 * se);
            final ulFrac = curTdd > 0 ? curTdd : 0.25;
            rxMbps = solo * (curTdd > 0 ? (1.0 - ulFrac - 0.05).clamp(0.1, 0.9) : 1.0);
            txMbps = txMbps > 0 ? txMbps : solo * ulFrac;
          }
        }
        if (txMbps <= 0) txMbps = rxMbps * 0.75;
      }

      final upPkts = isEnd ? 0.0 : txMbps / 12.0;
      final downPkts = isEnd ? 0.0 : rxMbps / 12.0;
      if (!isEnd) {
        upSum += upPkts;
        downSum += downPkts;
        busySum += curBusy;
        minRssi = math.min(minRssi, curRssi);
        maxRssi = math.max(maxRssi, curRssi);
        if (ev.isNotEmpty) hoCount++;
        activeCount++;
      }

      final synthComment =
          'RADIO tech=$curTech id=$curApId freq=$curFreq bw=${curBw}M rssi=${curRssi.toStringAsFixed(0)} busy=${curBusy.toStringAsFixed(2)} bg=$curUsers($curBgMode/$curQdisc)'
          '${ev.isNotEmpty && !isEnd ? " event=$ev" : ""}'
          '${rawCmt.isNotEmpty ? " | $rawCmt" : ""}';

      final estAirDelay = (2.0 + curBusy * 12.0);
      final isHardFlush = ev.contains('HARD_');

      parsedRows.add(
        ParsedSlotRow(
          rowIndex: i,
          timeMs: t,
          batchIndexInMs: 1,
          totalBatchesInMs: 1,
          explicitUpCap: upPkts,
          effectiveUpCap: upPkts,
          explicitDownCap: downPkts,
          effectiveDownCap: downPkts,
          explicitUpDelay: isHardFlush ? -1.0 : estAirDelay,
          effectiveUpDelay: estAirDelay,
          upDelayDelta: 0.0,
          isUpDrop: isHardFlush,
          explicitDownDelay: isHardFlush ? -1.0 : estAirDelay,
          effectiveDownDelay: estAirDelay,
          downDelayDelta: 0.0,
          isDownDrop: isHardFlush,
          explicitUpQueue: expStaQ,
          effectiveUpQueue: curStaQ,
          explicitDownQueue: expApQ,
          effectiveDownQueue: curApQ,
          comment: synthComment,
          isEndRow: isEnd,
          wirelessTech: curTech,
          wirelessApId: curApId,
          wirelessFreqMhz: curFreq,
          wirelessBwMhz: curBw,
          wirelessRssiDbm: curRssi,
          wirelessSinrDb: curSinr,
          wirelessBusyLoad: curBusy,
          wirelessBgUsers: curUsers,
          wirelessBgMode: curBgMode,
          wirelessApQdisc: curQdisc,
          wirelessTddUlRatio: curTdd,
          wirelessEvent: ev,
          wirelessRawComment: rawCmt,
        ),
      );
    }

    final durMs = parsedRows.isNotEmpty ? parsedRows.last.timeMs : 0;
    final n = math.max(activeCount, 1);
    return ParsedLinesV2Summary(
      isWireless: true,
      rows: parsedRows,
      durationMs: durMs,
      avgUpPktsPerMs: upSum / n,
      avgDownPktsPerMs: downSum / n,
      minUpDelayMs: 2.0,
      maxUpDelayMs: 12.0,
      minDownDelayMs: 2.0,
      maxDownDelayMs: 12.0,
      initialUpQueuePkts: initStaQ,
      initialDownQueuePkts: initApQ,
      upDropPackets: 0,
      downDropPackets: 0,
      multiBatchRowCount: 0,
      outageOrQueueRowCount: parsedRows.where((r) => r.hasQueueChange).length,
      minRssiDbm: minRssi.isFinite ? minRssi : -65.0,
      maxRssiDbm: maxRssi.isFinite ? maxRssi : -65.0,
      avgBusyLoad: busySum / n,
      handoverEventCount: hoCount,
    );
  }
}

class LinesV2VisualInspector extends StatefulWidget {
  final String csvText;
  final bool isZh;
  final bool isDark;

  const LinesV2VisualInspector({
    super.key,
    required this.csvText,
    required this.isZh,
    required this.isDark,
  });

  @override
  State<LinesV2VisualInspector> createState() => _LinesV2VisualInspectorState();
}

class _LinesV2VisualInspectorState extends State<LinesV2VisualInspector> {
  bool _showRawCsv = false;
  SlotRowFilter _filter = SlotRowFilter.all;

  String t(String zh, String en) => widget.isZh ? zh : en;

  static String _fmtNum(double v) {
    if ((v - v.roundToDouble()).abs() < 1e-5) {
      return v.round().toString();
    }
    return v
        .toStringAsFixed(2)
        .replaceAll(RegExp(r'0+$'), '')
        .replaceAll(RegExp(r'\.$'), '');
  }

  static String _fmtQueueBytes(int pkts) {
    final bytes = pkts * 1500;
    if (bytes >= 1000000) {
      return '${(bytes / 1000000.0).toStringAsFixed(2)} MB';
    }
    return '${(bytes / 1000.0).toStringAsFixed(0)} KB';
  }

  @override
  Widget build(BuildContext context) {
    final summary = ParsedLinesV2Summary.parse(widget.csvText);
    final scheme = Theme.of(context).colorScheme;

    final filteredRows = summary.rows.where((r) {
      switch (_filter) {
        case SlotRowFilter.all:
          return true;
        case SlotRowFilter.dropsOnly:
          return r.hasDrop;
        case SlotRowFilter.multiBatchOrDelayJump:
          return r.isMultiBatch || r.hasDelayJump;
        case SlotRowFilter.outageOrQueue:
          return r.isOutage || r.hasQueueChange;
      }
    }).toList();

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        // 1. 6-Card Physical Health Scorecard
        _buildScorecardGrid(summary),
        const SizedBox(height: 16),

        // 2. Full-Trace Multi-Dimensional Overview Chart
        _buildTimelineOverviewCard(summary, scheme),
        const SizedBox(height: 16),

        // 3. Filter Bar + View Switcher (Visual Slot Table <-> Raw CSV)
        Wrap(
          alignment: WrapAlignment.spaceBetween,
          crossAxisAlignment: WrapCrossAlignment.center,
          spacing: 12,
          runSpacing: 10,
          children: [
            Wrap(
              spacing: 8,
              runSpacing: 8,
              children: [
                _filterChip(
                  SlotRowFilter.all,
                  t('全部槽位 (${summary.rows.length})',
                      'All Slots (${summary.rows.length})'),
                  Icons.list_alt_rounded,
                  scheme.primary,
                ),
                _filterChip(
                  SlotRowFilter.dropsOnly,
                  t(
                    '丢包槽位 -1 (${summary.upDropPackets + summary.downDropPackets} 包)',
                    'Drop Slots -1 (${summary.upDropPackets + summary.downDropPackets} pkts)',
                  ),
                  Icons.cancel_outlined,
                  const Color(0xFFEF4444),
                ),
                _filterChip(
                  SlotRowFilter.multiBatchOrDelayJump,
                  t(
                    '同毫秒多批 / HARQ延迟跳变 (${summary.multiBatchRowCount})',
                    'Multi-Batch / Delay Jump (${summary.multiBatchRowCount})',
                  ),
                  Icons.bolt_rounded,
                  const Color(0xFFF59E0B),
                ),
                _filterChip(
                  SlotRowFilter.outageOrQueue,
                  t(
                    '断流 / 队列跳变 (${summary.outageOrQueueRowCount})',
                    'Outage / Queue Shift (${summary.outageOrQueueRowCount})',
                  ),
                  Icons.swap_vert_circle_outlined,
                  const Color(0xFF8B5CF6),
                ),
              ],
            ),
            SegmentedButton<bool>(
              segments: [
                ButtonSegment(
                  value: false,
                  icon: const Icon(Icons.table_rows_rounded, size: 16),
                  label: Text(t('可视化槽位表', 'Visual Table'),
                      style: const TextStyle(fontSize: 12)),
                ),
                ButtonSegment(
                  value: true,
                  icon: const Icon(Icons.code_rounded, size: 16),
                  label: Text(t('原始 CSV', 'Raw CSV'),
                      style: const TextStyle(fontSize: 12)),
                ),
              ],
              selected: {_showRawCsv},
              onSelectionChanged: (s) => setState(() => _showRawCsv = s.first),
            ),
          ],
        ),
        const SizedBox(height: 12),

        // 4. Visual Semantic Slot Table or Raw CSV Box
        if (_showRawCsv)
          _buildRawCsvView(scheme)
        else
          _buildSemanticSlotTable(filteredRows, scheme,
              isWireless: summary.isWireless),
      ],
    );
  }

  Widget _filterChip(
    SlotRowFilter value,
    String label,
    IconData icon,
    Color activeColor,
  ) {
    final selected = _filter == value;
    final scheme = Theme.of(context).colorScheme;
    return InkWell(
      borderRadius: BorderRadius.circular(10),
      onTap: () => setState(() => _filter = value),
      child: AnimatedContainer(
        duration: const Duration(milliseconds: 140),
        padding: const EdgeInsets.symmetric(horizontal: 11, vertical: 7),
        decoration: BoxDecoration(
          color: selected
              ? activeColor.withValues(alpha: 0.16)
              : scheme.surfaceContainerHighest.withValues(alpha: 0.4),
          borderRadius: BorderRadius.circular(10),
          border: Border.all(
            color: selected
                ? activeColor
                : scheme.outline.withValues(alpha: 0.16),
            width: selected ? 1.4 : 1,
          ),
        ),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: [
            Icon(
              icon,
              size: 15,
              color: selected
                  ? activeColor
                  : scheme.onSurface.withValues(alpha: 0.65),
            ),
            const SizedBox(width: 6),
            Text(
              label,
              style: TextStyle(
                fontSize: 12,
                fontWeight: selected ? FontWeight.w700 : FontWeight.w500,
                color: selected
                    ? activeColor
                    : scheme.onSurface.withValues(alpha: 0.85),
              ),
            ),
          ],
        ),
      ),
    );
  }

  Widget _buildScorecardGrid(ParsedLinesV2Summary s) {
    final upMbps = s.avgUpPktsPerMs * 12.0;
    final downMbps = s.avgDownPktsPerMs * 12.0;
    final baseRtt = s.minUpDelayMs + s.minDownDelayMs;

    final cards = s.isWireless
        ? [
            _scoreTile(
              title: t('信号强度范围 (RSSI / RSRP)', 'Signal Range (RSSI / RSRP)'),
              primary:
                  '${s.minRssiDbm.toStringAsFixed(0)} ~ ${s.maxRssiDbm.toStringAsFixed(0)} dBm',
              secondary: t('用于 ns-3 对数距离衰减与速率自适应',
                  'Drives ns-3 log-distance & MCS adaptation'),
              color: const Color(0xFF10B981),
              icon: Icons.signal_cellular_alt_rounded,
            ),
            _scoreTile(
              title: t('平均物理协商速率 (Tx / Rx PHY)', 'Avg PHY Link Speed'),
              primary:
                  '↑${upMbps.toStringAsFixed(0)} / ↓${downMbps.toStringAsFixed(0)} Mbps',
              secondary: t('无线空口协商速率 (非有线容量)',
                  'Air PHY rate (not wired bottleneck cap)'),
              color: const Color(0xFF3B82F6),
              icon: Icons.wifi_tethering_rounded,
            ),
            _scoreTile(
              title: t('空口平均忙占率 (busy_load)', 'Avg Air Busy Load'),
              primary: '${(s.avgBusyLoad * 100.0).toStringAsFixed(1)} %',
              secondary: t('驱动 ns-3 多 STA CSMA/CA 背景竞争',
                  'Drives ns-3 multi-STA contention'),
              color: const Color(0xFFF59E0B),
              icon: Icons.groups_rounded,
            ),
            _scoreTile(
              title: t('AP / 终端双端队列 (ap / sta)', 'Dual Queues (AP / STA)'),
              primary:
                  '↓${s.initialDownQueuePkts} / ↑${s.initialUpQueuePkts} ${t("包", "pkts")}',
              secondary:
                  '≈ ${_fmtQueueBytes(s.initialDownQueuePkts)} / ${_fmtQueueBytes(s.initialUpQueuePkts)} • ${t("模式B实测/切换缩容", "TDD measured")}',
              color: const Color(0xFF8B5CF6),
              icon: Icons.storage_rounded,
            ),
            _scoreTile(
              title: t('漫游与切换事件 (event)', 'Roam & Handover Events'),
              primary: '${s.handoverEventCount} ${t("次", "events")}',
              secondary: t('含 ROAM_HOLD / SOFT_HO / HARD_HO_FLUSH',
                  'Includes ROAM_HOLD / SOFT_HO / HARD_HO_FLUSH'),
              color: const Color(0xFFEF4444),
              icon: Icons.cell_tower_rounded,
            ),
            _scoreTile(
              title: t('无线轨迹时长与采样行', 'Wireless Trace Duration'),
              primary:
                  '${(s.durationMs / 1000.0).toStringAsFixed(1)} s (${s.durationMs} ms)',
              secondary:
                  '${s.rows.length} ${t("行无线状态变化", "radio state rows")} • ${t("无有线延迟耦合", "decoupled from WAN")}',
              color: const Color(0xFF14B8A6),
              icon: Icons.timeline_rounded,
            ),
          ]
        : [
            _scoreTile(
              title: t('上行平均发包容量 (up_cap)', 'Avg Uplink Capacity'),
              primary:
                  '${s.avgUpPktsPerMs.toStringAsFixed(2)} ${t("包/ms", "pkts/ms")}',
              secondary: '≈ ${upMbps.toStringAsFixed(1)} Mbps (1500B/pkt)',
              color: const Color(0xFF14B8A6),
              icon: Icons.north_east_rounded,
            ),
            _scoreTile(
              title: t('下行平均发包容量 (down_cap)', 'Avg Downlink Capacity'),
              primary:
                  '${s.avgDownPktsPerMs.toStringAsFixed(2)} ${t("包/ms", "pkts/ms")}',
              secondary: '≈ ${downMbps.toStringAsFixed(1)} Mbps (1500B/pkt)',
              color: const Color(0xFF3B82F6),
              icon: Icons.south_west_rounded,
            ),
            _scoreTile(
              title: t('单向延迟范围 (上 / 下)', 'One-Way Delay Range (Up / Down)'),
              primary:
                  '↑${_fmtNum(s.minUpDelayMs)}~${_fmtNum(s.maxUpDelayMs)}ms  ↓${_fmtNum(s.minDownDelayMs)}~${_fmtNum(s.maxDownDelayMs)}ms',
              secondary: '${t("最小基础 RTT", "Min Base RTT")}: ${_fmtNum(baseRtt)} ms',
              color: const Color(0xFFF59E0B),
              icon: Icons.timelapse_rounded,
            ),
            _scoreTile(
              title: t('瓶颈缓冲区容量 (queue)', 'Bottleneck Buffer (queue)'),
              primary:
                  '↑${s.initialUpQueuePkts} ${t("包", "pkts")} / ↓${s.initialDownQueuePkts} ${t("包", "pkts")}',
              secondary:
                  '≈ ${_fmtQueueBytes(s.initialUpQueuePkts)} / ${_fmtQueueBytes(s.initialDownQueuePkts)}',
              color: const Color(0xFF8B5CF6),
              icon: Icons.storage_rounded,
            ),
            _scoreTile(
              title: t('非拥塞物理丢包槽位 (delay=-1)', 'Physical Channel Drop Slots (-1)'),
              primary:
                  '↑${s.upDropPackets} ${t("包", "pkts")}  •  ↓${s.downDropPackets} ${t("包", "pkts")}',
              secondary: t('已剥离满载队列尾丢弃，仅记真信道丢包',
                  'Excludes buffer overflow drops'),
              color: const Color(0xFFEF4444),
              icon: Icons.warning_amber_rounded,
            ),
            _scoreTile(
              title: t('轨迹总时长与槽位行数', 'Trace Duration & Slot Rows'),
              primary:
                  '${(s.durationMs / 1000.0).toStringAsFixed(1)} s (${s.durationMs} ms)',
              secondary:
                  '${s.rows.length} ${t("行槽位事件", "slot rows")} • ${s.multiBatchRowCount} ${t("行微突发/重传", "micro-bursts")}',
              color: const Color(0xFF10B981),
              icon: Icons.timeline_rounded,
            ),
          ];

    return LayoutBuilder(
      builder: (context, box) {
        if (box.maxWidth < 600) {
          return Column(
            children: [
              Row(children: [
                Expanded(child: cards[0]),
                const SizedBox(width: 10),
                Expanded(child: cards[1]),
              ]),
              const SizedBox(height: 10),
              Row(children: [
                Expanded(child: cards[2]),
                const SizedBox(width: 10),
                Expanded(child: cards[3]),
              ]),
              const SizedBox(height: 10),
              Row(children: [
                Expanded(child: cards[4]),
                const SizedBox(width: 10),
                Expanded(child: cards[5]),
              ]),
            ],
          );
        }
        return Column(
          children: [
            Row(
              children: [
                Expanded(child: cards[0]),
                const SizedBox(width: 10),
                Expanded(child: cards[1]),
                const SizedBox(width: 10),
                Expanded(child: cards[2]),
              ],
            ),
            const SizedBox(height: 10),
            Row(
              children: [
                Expanded(child: cards[3]),
                const SizedBox(width: 10),
                Expanded(child: cards[4]),
                const SizedBox(width: 10),
                Expanded(child: cards[5]),
              ],
            ),
          ],
        );
      },
    );
  }

  Widget _scoreTile({
    required String title,
    required String primary,
    required String secondary,
    required Color color,
    required IconData icon,
  }) {
    final scheme = Theme.of(context).colorScheme;
    return Container(
      padding: const EdgeInsets.all(12),
      decoration: BoxDecoration(
        color: color.withValues(alpha: widget.isDark ? 0.10 : 0.07),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(
          color: color.withValues(alpha: widget.isDark ? 0.28 : 0.22),
        ),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(
            children: [
              Icon(icon, size: 15, color: color),
              const SizedBox(width: 6),
              Expanded(
                child: Text(
                  title,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: scheme.onSurface.withValues(alpha: 0.7),
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 6),
          SizedBox(
            height: 22,
            child: Align(
              alignment: Alignment.centerLeft,
              child: FittedBox(
                fit: BoxFit.scaleDown,
                alignment: Alignment.centerLeft,
                child: Text(
                  primary,
                  maxLines: 1,
                  style: TextStyle(
                    fontSize: 15.5,
                    fontWeight: FontWeight.w800,
                    color: color,
                  ),
                ),
              ),
            ),
          ),
          const SizedBox(height: 4),
          SizedBox(
            height: 28,
            child: Align(
              alignment: Alignment.topLeft,
              child: Text(
                secondary,
                maxLines: 2,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 11,
                  height: 1.25,
                  color: scheme.onSurface.withValues(alpha: 0.58),
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }

  Widget _buildTimelineOverviewCard(
    ParsedLinesV2Summary summary,
    ColorScheme scheme,
  ) {
    return Container(
      height: 155,
      padding: const EdgeInsets.fromLTRB(14, 10, 14, 10),
      decoration: BoxDecoration(
        color: widget.isDark
            ? const Color(0xFF0B1120)
            : const Color(0xFFF8FAFC),
        borderRadius: BorderRadius.circular(13),
        border: Border.all(
          color: widget.isDark
              ? Colors.white.withValues(alpha: 0.08)
              : const Color(0xFFE2E8F0),
        ),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: [
          Wrap(
            alignment: WrapAlignment.spaceBetween,
            crossAxisAlignment: WrapCrossAlignment.center,
            spacing: 10,
            runSpacing: 6,
            children: [
              Text(
                summary.isWireless
                    ? t(
                        '无线移动轨迹总览 (PHY 速率包络 • 空口争用估计 • 红点 = 硬切换清空队列)',
                        'Wireless Trace Overview (PHY Rate • Air Contention • Red = Hard Handover)',
                      )
                    : t(
                        '轨迹物理时间轴总览 (容量包络 • 单向延迟 • 红点 = delay=-1 丢包)',
                        'Trace Timeline Overview (Capacity • Delay • Red Dots = delay=-1 Drops)',
                      ),
                style: TextStyle(
                  fontSize: 11.5,
                  fontWeight: FontWeight.w600,
                  color: scheme.onSurface.withValues(alpha: 0.68),
                ),
              ),
              Wrap(
                spacing: 12,
                runSpacing: 4,
                children: summary.isWireless
                    ? [
                        _miniLegend(
                            const Color(0xFF14B8A6), t('Tx PHY', 'Tx PHY')),
                        _miniLegend(
                            const Color(0xFF3B82F6), t('Rx PHY', 'Rx PHY')),
                        _miniLegend(
                            const Color(0xFFF59E0B), t('空口抖动', 'Air Load')),
                        _miniLegend(
                            const Color(0xFFEF4444), t('硬切换', 'Hard HO')),
                      ]
                    : [
                        _miniLegend(
                            const Color(0xFF14B8A6), t('上行包/ms', 'Up pkts')),
                        _miniLegend(const Color(0xFF3B82F6),
                            t('下行包/ms', 'Down pkts')),
                        _miniLegend(
                            const Color(0xFFF59E0B), t('上行延迟', 'Up Delay')),
                        _miniLegend(
                            const Color(0xFFEF4444), t('丢包(-1)', 'Drop(-1)')),
                      ],
              ),
            ],
          ),
          const SizedBox(height: 8),
          Expanded(
            child: CustomPaint(
              painter: _SlotTimelineOverviewPainter(
                summary: summary,
                isDark: widget.isDark,
              ),
            ),
          ),
        ],
      ),
    );
  }

  Widget _miniLegend(Color color, String text) {
    return Row(
      mainAxisSize: MainAxisSize.min,
      children: [
        Container(
          width: 8,
          height: 8,
          decoration: BoxDecoration(color: color, shape: BoxShape.circle),
        ),
        const SizedBox(width: 4),
        Text(text, style: const TextStyle(fontSize: 11)),
      ],
    );
  }

  Widget _buildRawCsvView(ColorScheme scheme) {
    return Container(
      width: double.infinity,
      constraints: const BoxConstraints(minHeight: 240, maxHeight: 420),
      padding: const EdgeInsets.all(14),
      decoration: BoxDecoration(
        color: widget.isDark
            ? const Color(0xFF090D16)
            : const Color(0xFFF1F5F9),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(
          color: widget.isDark
              ? Colors.white.withValues(alpha: 0.08)
              : const Color(0xFFCBD5E1),
        ),
      ),
      child: SingleChildScrollView(
        child: SelectableText(
          widget.csvText,
          style: TextStyle(
            fontFamily: 'monospace',
            fontSize: 12.5,
            height: 1.5,
            color: scheme.onSurface,
          ),
        ),
      ),
    );
  }

  Widget _buildSemanticSlotTable(
    List<ParsedSlotRow> rows,
    ColorScheme scheme, {
    bool isWireless = false,
  }) {
    if (rows.isEmpty) {
      return Container(
        padding: const EdgeInsets.all(28),
        alignment: Alignment.center,
        decoration: BoxDecoration(
          color: scheme.surfaceContainerHighest.withValues(alpha: 0.25),
          borderRadius: BorderRadius.circular(12),
        ),
        child: Text(
          t('当前筛选条件下没有匹配的槽位行', 'No slot rows match the selected filter'),
          style: TextStyle(color: scheme.onSurface.withValues(alpha: 0.55)),
        ),
      );
    }

    return LayoutBuilder(
      builder: (context, box) {
        final tableWidth = math.max(box.maxWidth, 640.0);
        return Container(
          decoration: BoxDecoration(
            color: widget.isDark
                ? const Color(0xFF0B1120)
                : const Color(0xFFF8FAFC),
            borderRadius: BorderRadius.circular(12),
            border: Border.all(
              color: widget.isDark
                  ? Colors.white.withValues(alpha: 0.08)
                  : const Color(0xFFE2E8F0),
            ),
          ),
          child: ClipRRect(
            borderRadius: BorderRadius.circular(11),
            child: SingleChildScrollView(
              scrollDirection: Axis.horizontal,
              child: SizedBox(
                width: tableWidth,
                child: Column(
                  children: [
                    // Table Header
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 14, vertical: 10),
                      decoration: BoxDecoration(
                        color: scheme.surfaceContainerHighest
                            .withValues(alpha: 0.45),
                      ),
                      child: Row(
                        children: [
                          Expanded(
                            flex: 2,
                            child: Text(
                              t('时刻 (time)', 'Time (ms)'),
                              style: const TextStyle(
                                  fontSize: 12, fontWeight: FontWeight.w700),
                            ),
                          ),
                          Expanded(
                            flex: 4,
                            child: Text(
                              isWireless
                                  ? t('信号 (RSSI / SINR)', 'Signal (RSSI / SINR)')
                                  : t('上行槽位 (TCP 数据方向)',
                                      'Uplink Slot (TCP Data)'),
                              style: const TextStyle(
                                  fontSize: 12, fontWeight: FontWeight.w700),
                            ),
                          ),
                          Expanded(
                            flex: 4,
                            child: Text(
                              isWireless
                                  ? t('忙占率 (busy_load) & PHY',
                                      'Busy Load & PHY Rate')
                                  : t('下行槽位 (TCP ACK 方向)',
                                      'Downlink Slot (TCP ACK)'),
                              style: const TextStyle(
                                  fontSize: 12, fontWeight: FontWeight.w700),
                            ),
                          ),
                          Expanded(
                            flex: 3,
                            child: Text(
                              isWireless
                                  ? t('AP / 基站队列', 'AP / Cell Queue')
                                  : t('瓶颈队列 (上 / 下)', 'Queue (Up / Down)'),
                              style: const TextStyle(
                                  fontSize: 12, fontWeight: FontWeight.w700),
                            ),
                          ),
                          Expanded(
                            flex: 4,
                            child: Text(
                              isWireless
                                  ? t('接入点 / 漫游事件', 'AP / Roam Event')
                                  : t('物理语义 / 事件标签',
                                      'Physical Semantics / Comment'),
                              style: const TextStyle(
                                  fontSize: 12, fontWeight: FontWeight.w700),
                            ),
                          ),
                        ],
                      ),
                    ),
                    const Divider(height: 1, thickness: 1),
                    // Scrollable Virtualized Rows
                    ConstrainedBox(
                      constraints: const BoxConstraints(maxHeight: 400),
                      child: ListView.separated(
                        shrinkWrap: true,
                        itemCount: rows.length,
                        separatorBuilder: (context, index) => Divider(
                          height: 1,
                          thickness: 1,
                          color: scheme.outline.withValues(alpha: 0.1),
                        ),
                        itemBuilder: (context, idx) => isWireless
                            ? _buildWirelessTableRow(rows[idx], scheme)
                            : _buildSlotTableRow(rows[idx], scheme),
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
      },
    );
  }

  Widget _buildWirelessTableRow(ParsedSlotRow r, ColorScheme scheme) {
    final busyPct = (r.wirelessBusyLoad * 100.0).round();
    final busyColor = busyPct >= 55
        ? const Color(0xFFEF4444)
        : (busyPct >= 25 ? const Color(0xFFF59E0B) : const Color(0xFF10B981));
    final rssiColor = r.wirelessRssiDbm >= -65
        ? const Color(0xFF10B981)
        : (r.wirelessRssiDbm >= -78
            ? const Color(0xFFF59E0B)
            : const Color(0xFFEF4444));
    final hasEvent = r.wirelessEvent.isNotEmpty && !r.isEndRow;
    Color? rowBg;
    if (r.wirelessEvent.contains('HARD_')) {
      rowBg = const Color(0xFFEF4444).withValues(alpha: 0.10);
    } else if (hasEvent) {
      rowBg = const Color(0xFF8B5CF6).withValues(alpha: 0.08);
    } else if (busyPct >= 55) {
      rowBg = const Color(0xFFF59E0B).withValues(alpha: 0.07);
    }

    final txMbps = (r.effectiveUpCap * 12.0).round();
    final rxMbps = (r.effectiveDownCap * 12.0).round();

    return Container(
      color: rowBg,
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 9),
      child: Row(
        children: [
          // 1. Time
          Expanded(
            flex: 2,
            child: Text(
              '${r.timeMs} ms',
              style: const TextStyle(
                fontFamily: 'monospace',
                fontSize: 12.5,
                fontWeight: FontWeight.w700,
              ),
            ),
          ),
          // 2. Signal (RSSI / SINR)
          Expanded(
            flex: 4,
            child: r.isEndRow
                ? Text('END',
                    style: TextStyle(
                        fontSize: 12,
                        color: scheme.onSurface.withValues(alpha: 0.5)))
                : Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: [
                      Text(
                        '${r.wirelessRssiDbm.toStringAsFixed(0)} dBm',
                        style: TextStyle(
                          fontSize: 13,
                          fontWeight: FontWeight.w800,
                          color: rssiColor,
                        ),
                      ),
                      Text(
                        'SINR ${r.wirelessSinrDb.toStringAsFixed(0)} dB • ${r.wirelessTech} ${r.wirelessFreqMhz > 0 ? "${r.wirelessFreqMhz}M" : ""}${r.wirelessBwMhz > 0 ? "/${r.wirelessBwMhz}MHz" : ""}',
                        style: TextStyle(
                          fontSize: 11,
                          color: scheme.onSurface.withValues(alpha: 0.6),
                        ),
                      ),
                    ],
                  ),
          ),
          // 3. Busy Load & PHY Rate
          Expanded(
            flex: 4,
            child: r.isEndRow
                ? const SizedBox.shrink()
                : Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: [
                      Container(
                        padding: const EdgeInsets.symmetric(
                            horizontal: 7, vertical: 2),
                        decoration: BoxDecoration(
                          color: busyColor.withValues(alpha: 0.14),
                          borderRadius: BorderRadius.circular(6),
                        ),
                        child: Text(
                          'busy $busyPct%${r.wirelessBgUsers > 0 ? " • ${r.wirelessBgUsers}人 ${r.wirelessBgMode}" : ""}',
                          style: TextStyle(
                            fontSize: 11.5,
                            fontWeight: FontWeight.w800,
                            color: busyColor,
                          ),
                        ),
                      ),
                      const SizedBox(height: 2),
                      Text(
                        '↑$txMbps / ↓$rxMbps Mbps${r.wirelessApQdisc.isNotEmpty ? " • ${r.wirelessApQdisc}" : ""}${r.wirelessTddUlRatio > 0 ? " • UL ${(r.wirelessTddUlRatio * 100).round()}%" : ""}',
                        style: TextStyle(
                          fontSize: 11,
                          color: scheme.onSurface.withValues(alpha: 0.65),
                        ),
                      ),
                    ],
                  ),
          ),
          // 4. AP / Cell Queue
          Expanded(
            flex: 3,
            child: r.isEndRow
                ? const SizedBox.shrink()
                : Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: [
                      Text(
                        '↓${r.effectiveDownQueue} / ↑${r.effectiveUpQueue} ${t("包", "pkts")}',
                        style: const TextStyle(
                          fontSize: 12,
                          fontWeight: FontWeight.w700,
                        ),
                      ),
                      Text(
                        'AP ${_fmtQueueBytes(r.effectiveDownQueue)}',
                        style: TextStyle(
                          fontSize: 11,
                          color: scheme.onSurface.withValues(alpha: 0.55),
                        ),
                      ),
                    ],
                  ),
          ),
          // 5. AP ID / Roam Event / Comment
          Expanded(
            flex: 4,
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Wrap(
                  spacing: 6,
                  runSpacing: 4,
                  crossAxisAlignment: WrapCrossAlignment.center,
                  children: [
                    if (r.wirelessApId.isNotEmpty)
                      Text(
                        r.wirelessApId,
                        style: const TextStyle(
                          fontFamily: 'monospace',
                          fontSize: 11.5,
                          fontWeight: FontWeight.w700,
                        ),
                      ),
                    if (hasEvent)
                      Container(
                        padding: const EdgeInsets.symmetric(
                            horizontal: 6, vertical: 1.5),
                        decoration: BoxDecoration(
                          color: (r.wirelessEvent.contains('HARD_')
                                  ? const Color(0xFFEF4444)
                                  : const Color(0xFF8B5CF6))
                              .withValues(alpha: 0.16),
                          borderRadius: BorderRadius.circular(5),
                        ),
                        child: Text(
                          r.wirelessEvent,
                          style: TextStyle(
                            fontSize: 10.5,
                            fontWeight: FontWeight.w700,
                            color: r.wirelessEvent.contains('HARD_')
                                ? const Color(0xFFEF4444)
                                : const Color(0xFF8B5CF6),
                          ),
                        ),
                      ),
                  ],
                ),
                if (r.wirelessRawComment.isNotEmpty)
                  Text(
                    r.wirelessRawComment,
                    maxLines: 2,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 11,
                      color: scheme.onSurface.withValues(alpha: 0.6),
                    ),
                  ),
              ],
            ),
          ),
        ],
      ),
    );
  }

  Widget _buildSlotTableRow(ParsedSlotRow r, ColorScheme scheme) {
    Color? rowBg;
    if (r.hasDrop) {
      rowBg = const Color(0xFFEF4444).withValues(alpha: 0.10);
    } else if (r.isOutage) {
      rowBg = const Color(0xFF8B5CF6).withValues(alpha: 0.08);
    } else if (r.isMultiBatch) {
      rowBg = const Color(0xFFF59E0B).withValues(alpha: 0.07);
    }

    return Container(
      color: rowBg,
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 9),
      child: Row(
        children: [
          // 1. Time + Multi-batch badge
          Expanded(
            flex: 2,
            child: Wrap(
              crossAxisAlignment: WrapCrossAlignment.center,
              spacing: 6,
              runSpacing: 4,
              children: [
                Text(
                  '${r.timeMs} ms',
                  style: const TextStyle(
                    fontFamily: 'monospace',
                    fontSize: 12.5,
                    fontWeight: FontWeight.w700,
                  ),
                ),
                if (r.isMultiBatch)
                  Container(
                    padding:
                        const EdgeInsets.symmetric(horizontal: 5, vertical: 1),
                    decoration: BoxDecoration(
                      color: const Color(0xFFF59E0B).withValues(alpha: 0.2),
                      borderRadius: BorderRadius.circular(5),
                    ),
                    child: Text(
                      '#${r.batchIndexInMs}/${r.totalBatchesInMs}',
                      style: const TextStyle(
                        fontSize: 10.5,
                        fontWeight: FontWeight.w700,
                        color: Color(0xFFF59E0B),
                      ),
                    ),
                  ),
              ],
            ),
          ),

          // 2. Uplink Slot cell (Cap + Delay or Drop badge)
          Expanded(
            flex: 4,
            child: _buildDirectionSlotCell(
              isEndRow: r.isEndRow,
              isMultiBatch: r.isMultiBatch,
              explicitCap: r.explicitUpCap,
              effectiveCap: r.effectiveUpCap,
              explicitDelay: r.explicitUpDelay,
              effectiveDelay: r.effectiveUpDelay,
              delayDelta: r.upDelayDelta,
              isDrop: r.isUpDrop,
              accent: const Color(0xFF14B8A6),
            ),
          ),

          // 3. Downlink Slot cell
          Expanded(
            flex: 4,
            child: _buildDirectionSlotCell(
              isEndRow: r.isEndRow,
              isMultiBatch: r.isMultiBatch,
              explicitCap: r.explicitDownCap,
              effectiveCap: r.effectiveDownCap,
              explicitDelay: r.explicitDownDelay,
              effectiveDelay: r.effectiveDownDelay,
              delayDelta: r.downDelayDelta,
              isDrop: r.isDownDrop,
              accent: const Color(0xFF3B82F6),
            ),
          ),

          // 4. Queue cell (with carry-forward indicator)
          Expanded(
            flex: 3,
            child: _buildQueueCell(r, scheme),
          ),

          // 5. Semantic Badges + Comment
          Expanded(
            flex: 4,
            child: _buildSemanticBadgesCell(r, scheme),
          ),
        ],
      ),
    );
  }

  Widget _buildDirectionSlotCell({
    required bool isEndRow,
    required bool isMultiBatch,
    required double? explicitCap,
    required double effectiveCap,
    required double? explicitDelay,
    required double effectiveDelay,
    required double delayDelta,
    required bool isDrop,
    required Color accent,
  }) {
    final scheme = Theme.of(context).colorScheme;

    if (isEndRow) {
      return Text(
        t('0 包 (结束标记)', '0 pkts (End)'),
        style: TextStyle(
          fontSize: 12,
          color: scheme.onSurface.withValues(alpha: 0.45),
        ),
      );
    }

    // If this row is an additional batch on the same ms for the OTHER direction only
    if (isMultiBatch && explicitCap == null && explicitDelay == null) {
      return Text(
        '—',
        style: TextStyle(
          fontSize: 12,
          color: scheme.onSurface.withValues(alpha: 0.35),
        ),
      );
    }

    if (isDrop) {
      final dropCount = _fmtNum(effectiveCap);
      return Align(
        alignment: Alignment.centerLeft,
        child: Container(
          padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 3),
          decoration: BoxDecoration(
            color: const Color(0xFFEF4444).withValues(alpha: 0.18),
            borderRadius: BorderRadius.circular(6),
            border: Border.all(
              color: const Color(0xFFEF4444).withValues(alpha: 0.45),
            ),
          ),
          child: Row(
            mainAxisSize: MainAxisSize.min,
            children: [
              const Icon(Icons.close_rounded,
                  size: 13, color: Color(0xFFEF4444)),
              const SizedBox(width: 4),
              Flexible(
                child: Text(
                  t('丢弃 $dropCount 包 (-1)', 'Drop $dropCount pkt (-1)'),
                  overflow: TextOverflow.ellipsis,
                  style: const TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w700,
                    color: Color(0xFFEF4444),
                  ),
                ),
              ),
            ],
          ),
        ),
      );
    }

    if (effectiveCap == 0.0) {
      return Align(
        alignment: Alignment.centerLeft,
        child: Container(
          padding: const EdgeInsets.symmetric(horizontal: 7, vertical: 2),
          decoration: BoxDecoration(
            color: const Color(0xFF8B5CF6).withValues(alpha: 0.14),
            borderRadius: BorderRadius.circular(6),
          ),
          child: Text(
            t('0 包 (断流静默)', '0 pkts (Silent/Outage)'),
            style: const TextStyle(
              fontSize: 11.5,
              fontWeight: FontWeight.w600,
              color: Color(0xFF8B5CF6),
            ),
          ),
        ),
      );
    }

    final isDelayCarried = (explicitDelay == null);
    final capStr = '${_fmtNum(effectiveCap)} ${t("包", "pkts")}';
    final delayStr = '${_fmtNum(effectiveDelay)} ms';

    return Wrap(
      crossAxisAlignment: WrapCrossAlignment.center,
      spacing: 6,
      runSpacing: 4,
      children: [
        Text(
          capStr,
          style: TextStyle(
            fontSize: 12.5,
            fontWeight: FontWeight.w700,
            color: accent,
          ),
        ),
        Container(
          padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
          decoration: BoxDecoration(
            color: isDelayCarried
                ? scheme.surfaceContainerHighest.withValues(alpha: 0.5)
                : const Color(0xFFF59E0B).withValues(alpha: 0.16),
            borderRadius: BorderRadius.circular(5),
          ),
          child: Text(
            isDelayCarried ? '↪ $delayStr' : '@ $delayStr',
            style: TextStyle(
              fontFamily: 'monospace',
              fontSize: 11,
              fontWeight:
                  isDelayCarried ? FontWeight.w500 : FontWeight.w700,
              color: isDelayCarried
                  ? scheme.onSurface.withValues(alpha: 0.65)
                  : const Color(0xFFF59E0B),
            ),
          ),
        ),
        if (delayDelta.abs() >= 0.5)
          Text(
            delayDelta > 0
                ? '(+${_fmtNum(delayDelta)}ms)'
                : '(${_fmtNum(delayDelta)}ms)',
            style: TextStyle(
              fontSize: 11,
              fontWeight: FontWeight.w700,
              color: delayDelta > 0
                  ? const Color(0xFFF59E0B)
                  : const Color(0xFF10B981),
            ),
          ),
      ],
    );
  }

  Widget _buildQueueCell(ParsedSlotRow r, ColorScheme scheme) {
    final isExplicit =
        (r.explicitUpQueue != null || r.explicitDownQueue != null);
    final text = '${r.effectiveUpQueue} / ${r.effectiveDownQueue} ${t("包", "pkts")}';

    return Row(
      mainAxisSize: MainAxisSize.min,
      children: [
        if (!isExplicit)
          Text(
            '↪ ',
            style: TextStyle(
              fontSize: 11.5,
              color: scheme.onSurface.withValues(alpha: 0.45),
            ),
          ),
        Flexible(
          child: Text(
            text,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontFamily: 'monospace',
              fontSize: 11.5,
              fontWeight: isExplicit ? FontWeight.w700 : FontWeight.w400,
              color: isExplicit
                  ? const Color(0xFF8B5CF6)
                  : scheme.onSurface.withValues(alpha: 0.6),
            ),
          ),
        ),
      ],
    );
  }

  Widget _buildSemanticBadgesCell(ParsedSlotRow r, ColorScheme scheme) {
    final badges = <Widget>[];

    if (r.rowIndex == 1) {
      badges.add(_miniBadge(
          t('初始化', 'INIT'), const Color(0xFF10B981)));
    }
    if (r.comment.contains('RADIO ')) {
      String? tech;
      String? freq;
      String? rssi;
      String? busy;
      String? event;
      for (final tok in r.comment.split(RegExp(r'\s+'))) {
        if (tok.startsWith('tech=')) tech = tok.substring(5);
        if (tok.startsWith('freq=')) freq = tok.substring(5);
        if (tok.startsWith('rssi=')) rssi = tok.substring(5);
        if (tok.startsWith('busy=')) busy = tok.substring(5);
        if (tok.startsWith('event=')) event = tok.substring(6);
      }
      if (tech != null && rssi != null) {
        final bandStr = (tech == 'WIFI' && freq != null)
            ? ((int.tryParse(freq) ?? 5180) >= 4900 ? ' 5G' : ' 2.4G')
            : '';
        badges.add(_miniBadge(
          '$tech$bandStr ${rssi}dBm',
          const Color(0xFF0EA5E9),
        ));
      }
      if (busy != null) {
        final pct = ((double.tryParse(busy) ?? 0.0) * 100).round();
        badges.add(_miniBadge(
          t('空口忙 $pct%', 'Busy $pct%'),
          pct >= 45 ? const Color(0xFFF59E0B) : const Color(0xFF14B8A6),
        ));
      }
      if (event != null) {
        final label = event.contains('HARD_')
            ? t('跨网硬切换(清空队列)', 'HARD HO (FLUSH Q=0)')
            : (event.contains('BAND_STEER')
                ? t('5G/2.4G双频漫游(换队列)', 'BAND STEER (Q RESIZE)')
                : t('同网软切换(缓存迁移)', 'SOFT HO (HOLD Q)'));
        badges.add(_miniBadge(
          label,
          const Color(0xFFEC4899),
        ));
      }
    }
    if (r.hasDrop) {
      badges.add(_miniBadge(
          t('信道丢包', 'DROP'), const Color(0xFFEF4444)));
    }
    if (r.isMultiBatch) {
      badges.add(_miniBadge(
          t('同毫秒多批', 'BATCH'), const Color(0xFFF59E0B)));
    }
    if (r.hasDelayJump) {
      badges.add(_miniBadge(
          t('HARQ/延迟跳变', 'DELAY Δ'), const Color(0xFFF59E0B)));
    }
    if (r.isOutage) {
      final isFlush = (r.effectiveUpQueue == 0 || r.effectiveDownQueue == 0);
      badges.add(_miniBadge(
        isFlush ? t('硬断流清空', 'HARD DROP') : t('软断流缓存', 'RLC HOLD'),
        const Color(0xFF8B5CF6),
      ));
    } else if (r.hasQueueChange) {
      badges.add(_miniBadge(
          t('队列调整', 'QUEUE Δ'), const Color(0xFF8B5CF6)));
    }

    return Wrap(
      crossAxisAlignment: WrapCrossAlignment.center,
      spacing: 6,
      runSpacing: 4,
      children: [
        ...badges,
        if (r.comment.isNotEmpty)
          Text(
            r.comment,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontSize: 11.5,
              color: scheme.onSurface.withValues(alpha: 0.75),
            ),
          ),
      ],
    );
  }

  Widget _miniBadge(String label, Color color) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
      decoration: BoxDecoration(
        color: color.withValues(alpha: 0.16),
        borderRadius: BorderRadius.circular(5),
      ),
      child: Text(
        label,
        style: TextStyle(
          fontSize: 10.5,
          fontWeight: FontWeight.w700,
          color: color,
        ),
      ),
    );
  }
}

// -----------------------------------------------------------------------------
// Timeline Overview Painter for Synthesized Lines v2 Trace
// -----------------------------------------------------------------------------

class _SlotTimelineOverviewPainter extends CustomPainter {
  final ParsedLinesV2Summary summary;
  final bool isDark;

  _SlotTimelineOverviewPainter({
    required this.summary,
    required this.isDark,
  });

  @override
  void paint(Canvas canvas, Size size) {
    final rows = summary.rows;
    if (rows.length < 2) return;

    final gridPaint = Paint()
      ..color = isDark
          ? Colors.white.withValues(alpha: 0.06)
          : Colors.black.withValues(alpha: 0.06)
      ..strokeWidth = 1;
    for (var i = 1; i <= 2; i++) {
      final y = size.height * i / 3;
      canvas.drawLine(Offset(0, y), Offset(size.width, y), gridPaint);
    }

    var maxCap = 4.0;
    var maxDelay = 30.0;
    for (final r in rows) {
      maxCap = math.max(maxCap, math.max(r.effectiveUpCap, r.effectiveDownCap));
      maxDelay =
          math.max(maxDelay, math.max(r.effectiveUpDelay, r.effectiveDownDelay));
    }
    maxCap *= 1.15;
    maxDelay *= 1.2;

    final n = rows.length;
    double xAt(int idx) => size.width * idx / math.max(n - 1, 1);

    // Draw Downlink & Uplink capacity step/envelope lines
    _drawSeries(
      canvas,
      size,
      [for (final r in rows) r.effectiveDownCap],
      maxCap,
      const Color(0xFF3B82F6),
      fillAlpha: 0.12,
    );
    _drawSeries(
      canvas,
      size,
      [for (final r in rows) r.effectiveUpCap],
      maxCap,
      const Color(0xFF14B8A6),
      fillAlpha: 0.18,
    );
    // Draw Uplink Delay curve
    _drawSeries(
      canvas,
      size,
      [for (final r in rows) r.effectiveUpDelay],
      maxDelay,
      const Color(0xFFF59E0B),
      fillAlpha: 0.0,
      strokeWidth: 1.8,
    );

    // Highlight every `delay = -1` drop slot with a bright red marker
    final dropPaint = Paint()
      ..color = const Color(0xFFEF4444)
      ..style = PaintingStyle.fill;
    final dropHalo = Paint()
      ..color = const Color(0xFFEF4444).withValues(alpha: 0.28)
      ..style = PaintingStyle.fill;

    for (var i = 0; i < n; i++) {
      if (rows[i].hasDrop) {
        final x = xAt(i);
        final y = size.height * 0.22;
        canvas.drawCircle(Offset(x, y), 7, dropHalo);
        canvas.drawCircle(Offset(x, y), 3.8, dropPaint);
      }
    }
  }

  void _drawSeries(
    Canvas canvas,
    Size size,
    List<double> values,
    double maxY,
    Color color, {
    double fillAlpha = 0.15,
    double strokeWidth = 2.0,
  }) {
    if (values.length < 2 || maxY <= 0) return;
    final path = Path();
    final fill = Path();
    final n = values.length;

    for (var i = 0; i < n; i++) {
      final x = size.width * i / math.max(n - 1, 1);
      final norm = (values[i] / maxY).clamp(0.0, 1.0);
      final y = size.height * (1.0 - norm * 0.90);
      if (i == 0) {
        path.moveTo(x, y);
        fill.moveTo(x, size.height);
        fill.lineTo(x, y);
      } else {
        path.lineTo(x, y);
        fill.lineTo(x, y);
      }
    }

    if (fillAlpha > 0) {
      fill.lineTo(size.width, size.height);
      fill.close();
      final fillPaint = Paint()
        ..shader = LinearGradient(
          begin: Alignment.topCenter,
          end: Alignment.bottomCenter,
          colors: [
            color.withValues(alpha: fillAlpha),
            color.withValues(alpha: 0.0),
          ],
        ).createShader(Rect.fromLTWH(0, 0, size.width, size.height));
      canvas.drawPath(fill, fillPaint);
    }

    final linePaint = Paint()
      ..color = color
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeWidth
      ..strokeCap = StrokeCap.round
      ..strokeJoin = StrokeJoin.round;
    canvas.drawPath(path, linePaint);
  }

  @override
  bool shouldRepaint(covariant _SlotTimelineOverviewPainter oldDelegate) =>
      oldDelegate.summary.rows.length != summary.rows.length ||
      oldDelegate.isDark != isDark;
}
