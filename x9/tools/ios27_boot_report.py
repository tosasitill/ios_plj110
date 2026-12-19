#!/usr/bin/env python3
"""Summarize each PLJ110 boot interval in USB logs, including truncated captures.

USB events report transport only, never Trust, pairing or TLS.
Cellular counters are snapshots; WDS Start lines are not active calls.
Control-ready, default-card acknowledgements and QMUX I/O do not imply
a data route. handshake_tail counts the latest run of equal sampled
query/accept/reset counters, not proof that the hardware stopped.
Release lines may be sampled. Board resets are requests, not proof of a
physical reset; a camera reservation or worker start is not a preview.
Counts are observations. An absent line does not prove a successful operation.
No device access, symbol dumps, raw paths from the device, or image data.

Optional, on macOS: --poster-archive R.logarchive R-usb.txt
Separate signals: a /private/var capability warning is not evidence of a
store migration failure. Archive and USB clocks have different origins.
"""
import argparse
import collections
import json
from pathlib import Path
import re

IDENTITY = re.compile(r'PLJ110 IDENTITY: product=(\S+) board=(\S+)')
TIME = re.compile(r'^\[\s*([0-9]+\.[0-9]+)\]')
# The shim can leave its final lk50 timestamp glued to the kernel banner.
SHIM_PREFIX = re.compile(r'^lk50:\d+:[0-9a-fA-F]{1,16}:?(?=\[)')
LOCKDOWN_EXEC = re.compile(r'PLJ110 exec: pid=\d+ ppid=\d+ lockdownd$')
UI_EXEC = re.compile(r'PLJ110 exec: pid=\d+ ppid=\d+ (PosterBoard|fontservicesd)$')
VAR_NO_DP = 'mount point (/private/var) does not support Data Protection'
# The worker prints "MTU3 USB2 ECM ready" in mux mode as well. Only
# ue0-specific lines attest to ECM. Even err=0 may mean static IP was disabled.
ECM_ATTACH = re.compile(r'PLJ110 USB: native BSD ue0 attached, static IPv4 err=(-?\d{1,10});')
USB_EVENTS = {
    'PLJ110 USB: ue0 link up (': 'usb_ecm_link_up',
    'PLJ110 USB: ue0 link down (': 'usb_ecm_link_down',
    'PLJ110 USB LOG polling active;': 'usb_ep0_log_worker',
    'PLJ110 USB MUX: lockdownd listener reached before USB attach (': 'usb_local_listener_ready',
    'PLJ110 USB MUX: lockdownd listener wait expired;': 'usb_local_listener_timeout',
    'PLJ110 USB MUX: usbmux profile armed (': 'usb_mux_armed',
    'PLJ110 USB MUX: Apple usbmux profile configured (': 'usb_mux_configured',
    'PLJ110 USB MUX: first host mux traffic (': 'usb_mux_host_traffic',
    'PLJ110 USB MUX: first loopback service connection (port 62078)': 'usb_mux_lockdown_socket',
}
CRASH = re.compile(r'CRASH ([\w.-]+)\[\d+\] sig (\d+)')
METAL = re.compile(r'PLJ110 RENDER EXTERNAL: active plugin=PLJ110GeneralMetal(\d+)')
ICON = re.compile(r'DBG pass#(\d+) readback status=4 err=- via=iosurface-rgba16f ok=1 .*?nonzero=(\d+)/(\d+) opaque=(\d+)')
AKS = re.compile(r'PLJ110 AKS: .*? sel (\d+) .*? -> (0x[0-9a-fA-F]+)')
CAMERA = re.compile(r'PLJ110 (CAMERA|TORCH): bridge unavailable errno=(\d+)')
SHADER = re.compile(r'PLJ110 NMV2: shader FAILED name=([\w.]+)')
REBOOT = re.compile(r'rebooting due to critical process crashes: ([\w.-]+)')
FIRMWARE_OPEN = re.compile(r'PLJ110 CC OPEN: path=/private/preboot/[0-9A-Fa-f]+/usr/local/standalone/firmware/Baseband/Mav24/[^ ]+ flags=\w+ errno=(\d+)')
HANDSHAKE = re.compile(r'COACHZ baseband: handshake \d+ s: protocol queries (\d{1,20}) accepted (\d{1,20});'
                       r'[^;\r\n]{0,100}(?:;[^;\r\n]{0,100})? resets (\d{1,20})(?=;|$)')
CELL_PORT = re.compile(r'COACHZ baseband: \d+ s: \d+ QMI services, .*?; data port step (\d{1,10}), '
                       r'(\d{1,10}) endpoints named, (\d{1,10}) activations\b')
CELL_DISCOVERY = re.compile(r'COACHZ baseband: \d+ s: \d+ QMI services, (\d{1,10}) clients, dropped \d+/\d+; '
                            r'sahara state (\d{1,10}), \d+ executes, (\d{1,10}) requests;')
CELL_CHANNEL = re.compile(r'COACHZ baseband: (pbl|sahara|qmux[12]): user clients \d+ methods 0x[0-9a-fA-F]+ '
                          r'opens (\d{1,10}), in (\d{1,10}) frames \d+ bytes, out (\d{1,10}) frames\b')
CELL_CONTROL = re.compile(r'PLJ110 CELL CONTROL: online ([01]) stage (\d{1,10}) token \d+ hold [01] '
                          r'control-ready ([01]) session-ready ([01]) dpmaif-ready ([01])\b')
CELL_DDS = re.compile(r'PLJ110 DDS: 020e result (-?\d{1,10}) target SIM[12] same-card-epoch ([01]) '
                      r'current-known ([01]) late ([01])$')
CELL_RX = re.compile(r'PLJ110 CELL RX: totals accepted (\d{1,20}) descriptor-drop \d+ route (\d{1,20}) no-receiver\b')
WDS_START = re.compile(r'PLJ110 WDS: Start msg 0x0020 SIM[12] mux \d+ family \d+ APN length \d+ '
                       r'native-ready [01] session-ready [01]\b')
CELL_SAHARA = re.compile(r'COACHZ baseband: sahara (finished|failed), image [0-9]{1,10} of [0-9]{1,10} ')
CELL_BOARD = re.compile(r'COACHZ baseband: board #[0-9]{1,10} selector (0|6|27) scalar-in [01] '
                        r'scalar-out 0/0 struct-in 0 struct-out 0 -> 0x0 state-input [01] value ([0-9]{1,10}) '
                        r'manager [0-9]{1,10} baseband [0-9]{1,10} power [01] resets ([0-9]{1,10})$')
CELL_RELEASE = re.compile(r'PLJ110 BB: DEL_CLIENT port 0x[0-9a-fA-F]{1,8}(?: total ([0-9]{1,20}))?$')
CELL_TOTAL = re.compile(r'PLJ110 BB: [0-9]{1,10} s: client releases ([0-9]{1,20})$')
MEDIA_PREFIX = 'PLJ110 CAMERA BRIDGE: PLJ110 CAMERA MEDIA: '
MEDIA_STAGE = {
    'create_ok': re.compile(r'entry27: ISPCaptureDeviceCreate status=0\b'),
    'reserved': re.compile(r'stream reserved: camera=([1-3]) \(no hardware until graph Start\)'),
    'released_idle': re.compile(r'stream reservation released: camera=([1-3]) \(never started, no hardware\)'),
    'graph_requested': re.compile(r'stream begin requested: graph=1\b'),
    'worker_began': re.compile(r'stream: physical frames begin \(format -?[0-9]{1,10}, graph=[01]\)'),
    'kernel_header': re.compile(r'frames of [0-9]{1,10}x[0-9]{1,10} from the kernel '),
}
FAULT = re.compile(r'PLJ110 RENDER FAULT: group=(\d+) slot=(\d+) id=(\d+) phase=([\w-]+) addr=[0-9a-fA-F]+ status=([0-9a-fA-F]+)')
PREBOOT = re.compile(r'PLJ110 CC STAT: path=/private/preboot/[0-9A-Fa-f]+/usr/local/standalone/firmware/Baseband/Mav24 errno=(\d+)')
ROUTE = re.compile(r'PLJ110 CELL ROUTE: mux ([1-4]) bound ([01]) [^\r\n]{0,200}? TX \d+/(\d{1,20})B RX \d+/(\d{1,20})B\b')
HEAP = re.compile(r'PLJ110 NMV2: newTexture allocation failed .*?caller=([\w.-]+)')
CADENCE = re.compile(r'PLJ110 DISPLAY cadence: target=\d+ elapsed_ms=(\d+) ticks=\d+ copies=(\d+) submits=(\d+) missed=(\d+) .*?copy_avg_us=(\d+) copy_max_us=(\d+)')


def record_recovery(cell, message, point):
    # Only the first 64 board calls are logged; never infer a count of
    # resets from these markers or from the number of Sahara cycles.
    if match := CELL_SAHARA.match(message):
        key = 'sahara_' + match[1]
    elif match := CELL_BOARD.fullmatch(message):
        if match[1] == '27' and match[2] != '5':
            return
        key = 'state_5' if match[1] == '27' else 'board_reset'
    elif message == 'PLJ110 QMI AT: DMS 0x002e set operating mode 4':
        key = 'dms_mode_4'
    elif match := CELL_RELEASE.fullmatch(message):
        key = 'del_client'
        if match[1]:
            cell.setdefault('recovery', {})['last_release_total'] = dict(point, value=int(match[1]))
    elif match := CELL_TOTAL.fullmatch(message):
        cell.setdefault('recovery', {})['last_release_total'] = dict(point, value=int(match[1]))
        return
    else:
        return
    entry = cell.setdefault('recovery', {}).setdefault(key, dict(first=point, lines=0))
    entry['lines'] += 1


def record_camera(current, message, point):
    for kind, pattern in MEDIA_STAGE.items():
        if match := pattern.match(message):
            # A reservation, a graph request, a worker and a kernel header
            # are separate observations. Do not copy addresses or payloads.
            key = f'{kind}_{match[1]}' if match.lastindex else kind
            entry = current.setdefault('camera_capture', {}).setdefault(key, dict(first=point, lines=0))
            entry['lines'] += 1
            break


def record_cellular(current, message, point):
    """Record only timestamped stage counters, never a client ID, token or payload."""
    cell = current['cellular']
    number = point['line']
    if match := HANDSHAKE.match(message):
        counters = dict(zip(('queries', 'accepted', 'resets'), map(int, match.groups())))
        previous = current['last_handshake']
        if (previous and point['time_s'] > previous['time_s']
                and all(previous[k] == v for k, v in counters.items())):
            cell['handshake_tail']['samples'] += 1
        else:
            cell['handshake_tail'] = dict(first=point, samples=1)
        current['last_handshake'] = dict(point, **counters)
    elif match := CELL_PORT.match(message):
        step, endpoints, activations = map(int, match.groups())
        cell['last_port'] = dict(line=number, step=step, endpoints=endpoints, activations=activations)
        if discovery := CELL_DISCOVERY.match(message):
            clients, state, requests = map(int, discovery.groups())
            cell['last_discovery'] = dict(point, clients=clients, sahara_state=state, sahara_requests=requests)
    elif match := CELL_CHANNEL.match(message):
        opens, inbound, outbound = map(int, match.groups()[1:])
        counts = dict(line=number, opens=opens, in_frames=inbound, out_frames=outbound)
        if match[1] == 'pbl':
            cell['last_pbl'] = counts
        else:
            cell.setdefault('last_channels', {})[match[1]] = dict(counts, time_s=point['time_s'])
    elif match := CELL_RX.match(message):
        cell['last_rx'] = dict(line=number, accepted=int(match[1]), route_drops=int(match[2]))
    elif match := ROUTE.match(message):
        mux, bound, tx, rx = map(int, match.groups())
        current['last_routes'][mux] = dict(line=number, bound=bound, tx_bytes=tx, rx_bytes=rx)
    elif match := CELL_CONTROL.match(message):
        online, stage, control, session, dpmaif = map(int, match.groups())
        cell['last_control'] = dict(point, online=online, stage=stage, control_ready=control,
                                    session_ready=session, dpmaif_ready=dpmaif)
    elif match := CELL_DDS.match(message):
        result, same_epoch, known, late = map(int, match.groups())
        cell['last_dds'] = dict(point, result=result, same_card_epoch=same_epoch, current_known=known, late=late)
    elif WDS_START.match(message):
        cell['wds_start_lines'] += 1
    else:
        record_recovery(cell, message, point)


def interval():
    return dict(kernel_line=None, identity=None, plugin=None, events=[], crashes=collections.Counter(),
                aks_results=collections.Counter(), bridge_errno={}, shader_failures=collections.Counter(), icon_samples=[],
                mav24_open_errno=collections.Counter(), last_handshake=None,
                cellular=dict(last_port=None, last_pbl=None, last_rx=None, wds_start_lines=0),
                texture_failures=collections.Counter(), last_routes={}, stitched_refusals=0,
                display=collections.Counter(), last_time_s=None)


def read_log(lines):
    current = interval()
    for number, line in enumerate(lines, 1):
        banner = 'Darwin Kernel Version ' in line
        if banner:
            line = SHIM_PREFIX.sub('', line)
        stamp = TIME.match(line)
        if banner and stamp:
            if (current['kernel_line'] or current['identity'] or current['events'] or current['crashes']
                    or current['last_handshake'] or current['last_routes'] or current.get('camera_capture')
                    or any(current['cellular'].values())):
                yield current
                current = interval()
            current['kernel_line'] = number
        if match := IDENTITY.search(line):
            if current['identity'] is not None:
                yield current
                current = interval()
            current['identity'] = dict(product=match[1], board=match[2], line=number)
        if stamp:
            current['last_time_s'] = float(stamp[1])

        def event(kind, **fields):
            current['events'].append(dict(line=number, time_s=current['last_time_s'], kind=kind, **fields))

        if stamp and ('COACHZ baseband:' in line or 'PLJ110 QMI AT:' in line or 'PLJ110 BB:' in line
                      or 'PLJ110 CELL ' in line or 'PLJ110 DDS:' in line or 'PLJ110 WDS: Start' in line
                      or MEDIA_PREFIX in line):
            message = line[stamp.end():].strip()
            point = dict(line=number, time_s=current['last_time_s'])
            if message.startswith(MEDIA_PREFIX):
                record_camera(current, message[len(MEDIA_PREFIX):], point)
            else:
                record_cellular(current, message, point)

        # A local listener probe is not a connection from the Mac. Neither
        # observation attests to an authenticated session. Keep only event tags.
        if stamp and ('PLJ110 USB' in line or 'PLJ110 exec: ' in line or VAR_NO_DP in line):
            message = line[stamp.end():].strip()
            if LOCKDOWN_EXEC.fullmatch(message):
                event('lockdownd_exec')
            elif match := UI_EXEC.fullmatch(message):
                event(match[1].lower() + '_exec')
            elif message.startswith(VAR_NO_DP):
                # The logger can append the next boot-argument fragment
                # without a line break. Never copy it into the report.
                event('var_data_protection_unsupported')
            elif match := ECM_ATTACH.match(message):
                event('usb_ecm_attached', static_ipv4_errno=int(match[1]))
            for prefix, kind in USB_EVENTS.items():
                if message.startswith(prefix):
                    event(kind)
                    break

        if match := METAL.search(line):
            current['plugin'] = int(match[1])
        elif match := CRASH.search(line):
            current['crashes'][f'{match[1]} SIG{match[2]}'] += 1
        elif match := REBOOT.search(line):
            event('critical_process_reboot', process=match[1])
        elif '|SpringBoard|' in line and 'CASecureIndicatorLayerInvalidName' in line:
            event('invalid_indicator', name='Camera' if 'name Camera' in line else 'unknown')
        elif 'panic(cpu' in line:
            event('panic')
        elif 'PLJ110 SIL: camera and microphone manifest verified' in line:
            event('indicator_manifest_verified')
        elif 'init_data_protection: No SEP present' in line:
            event('sep_absent')
        elif 'PLJ110 AKS: AppleKeyStore registered (no passcode, unlocked)' in line:
            event('software_keystore')
        elif 'PLJ110 CAMERA NATIVE REGISTER: errno=0' in line:
            event('camera_sensor_registration')
        elif match := AKS.search(line):
            current['aks_results'][f'sel {match[1]} {match[2]}'] += 1
        elif match := CAMERA.search(line):
            current['bridge_errno'][match[1]] = int(match[2])
        elif 'PLJ110 NMV2: pipeline refused:' in line:
            event('render_pipeline_refused')
        elif match := SHADER.search(line):
            current['shader_failures'][match[1]] += 1
        elif 'caller=iconservicesagent' in line and (match := ICON.search(line)):
            current['icon_samples'].append(dict(line=number, **dict(zip(
                ('pass', 'nonzero', 'sampled', 'opaque'), map(int, match.groups())))))
        elif match := FAULT.search(line):
            event('gpu_fault', group=int(match[1]), slot=int(match[2]), submission=int(match[3]),
                  phase=match[4], status=match[5])
        elif match := FIRMWARE_OPEN.search(line):
            current['mav24_open_errno'][match[1]] += 1
        elif match := PREBOOT.search(line):
            event('mav24_stat', errno=int(match[1]))
        elif match := HEAP.search(line):
            current['texture_failures'][match[1]] += 1
        elif 'caller=iconservicesagent' in line and 'library refused: stitched libraries' in line:
            current['stitched_refusals'] += 1
        elif 'PLJ110 JETSAM: iconservicesagent' in line:
            event('icon_budget_applied')
        elif 'process iconservicesagen' in line and 'crossed memory high watermark' in line:
            event('icon_high_watermark')
        elif match := CADENCE.search(line):
            elapsed, copies, submits, missed, avg, maximum = map(int, match.groups())
            display = current['display']
            display.update(windows=1, elapsed_ms=elapsed, copies=copies, submits=submits,
                           missed=missed, weighted_us=copies*avg)
            display['max_copy_us'] = max(display['max_copy_us'], maximum)
    yield current


def summarize(path):
    with path.open(errors='replace', newline='\n') as lines:
        for record in read_log(lines):
            display = record['display']
            weighted = display.pop('weighted_us', 0)
            if display['copies']:
                display['approx_mean_copy_us'] = round(weighted / display['copies'], 1)
            yield record


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('logs', nargs='+', type=Path)
    parser.add_argument('--poster-archive', type=Path, help='D93 24A446 logarchive; '
                        'separate archive evidence, exit 1 on a confirmed store failure')
    args = parser.parse_args()
    if args.poster_archive is None:
        print(json.dumps([dict(log=p.name, intervals=list(summarize(p))) for p in args.logs], indent=2))
    else:
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from ios27_poster_report import summarize_archive

        if len(args.logs) != 1:
            parser.error('--poster-archive takes exactly one USB capture')
        try:
            archive = summarize_archive(args.poster_archive)
            # Whitelist the USB side too. Do not attribute a different
            # boot's warning to this archive or emit identifiers/filenames.
            boots = []
            for record in summarize(args.logs[0]):
                stages = [e for e in record['events'] if e['kind'] in (
                    'var_data_protection_unsupported', 'sep_absent',
                    'posterboard_exec', 'fontservicesd_exec')]
                boots.append(dict(last_time_s=record['last_time_s'], events=stages,
                                  posterboard_sig5=record['crashes']['PosterBoard SIG5']))
        except (OSError, ValueError):
            parser.error('cannot read USB capture or D93 24A446 archive; use macOS, '
                         'one boot, intact Persist/Special traces and the matching shared cache')
        print(json.dumps(dict(usb_intervals=boots, poster_archive=archive), indent=2))
        raise SystemExit(int(bool(archive['blockers'])))
