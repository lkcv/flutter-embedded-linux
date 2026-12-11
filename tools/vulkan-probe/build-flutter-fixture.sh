#!/usr/bin/env bash
set -euo pipefail
SOURCE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
FIXTURE="$SOURCE/../../build/vulkan-flutter-fixture"
FLUTTER="${1:?Pass the pinned Flutter SDK bin/flutter path}"
FLUTTER="$(realpath "$FLUTTER")"
mkdir -p "$FIXTURE"
if [[ ! -f "$FIXTURE/pubspec.yaml" ]]; then
  "$FLUTTER" create --platforms=linux --project-name vulkan_probe_fixture --no-pub "$FIXTURE"
fi
cat > "$FIXTURE/lib/main.dart" <<'DART'
import 'package:flutter/scheduler.dart';
import 'package:flutter/widgets.dart';

void main() => runApp(const Probe());

class Probe extends StatefulWidget {
  const Probe({super.key});
  @override
  State<Probe> createState() => _ProbeState();
}

class _ProbeState extends State<Probe> with SingleTickerProviderStateMixin {
  late final Ticker ticker;
  double time = 0;
  @override
  void initState() {
    super.initState();
    ticker = createTicker((elapsed) {
      setState(() => time = elapsed.inMicroseconds / 1000000);
    })..start();
  }
  @override
  void dispose() {
    ticker.dispose();
    super.dispose();
  }
  @override
  Widget build(BuildContext context) => Directionality(
    textDirection: TextDirection.ltr,
    child: ColoredBox(
      color: const Color(0xff151922),
      child: Center(child: Column(
        mainAxisSize: MainAxisSize.min,
        children: [
          Transform.rotate(angle: time, child: Container(
            width: 160, height: 160,
            decoration: BoxDecoration(
              borderRadius: BorderRadius.circular(24),
              gradient: const LinearGradient(colors: [Color(0xff879fff), Color(0xffffaa60)]),
            ),
          )),
          const SizedBox(height: 64),
          Text('Impeller / Vulkan  ${time.toStringAsFixed(2)} s',
            style: const TextStyle(fontSize: 30, color: Color(0xffffffff))),
          const SizedBox(height: 16),
          const Text('Native Wayland presentation probe',
            style: TextStyle(fontSize: 18, color: Color(0xffaabbcc))),
        ],
      )),
    ),
  );
}
DART
cd "$FIXTURE"
"$FLUTTER" build linux --release
printf '\nFixture bundle: %s/build/linux/x64/release/bundle\n' "$FIXTURE"
