"""Keep private 24A446 plist inputs out of Git. Use a verified local cache
when the original read-only System image is no longer mounted."""
from pathlib import Path
import hashlib
import os
import plistlib

HERE = Path(__file__).resolve().parent
HEADER = HERE.parent / 'kernel/generated/plj110_tunings27.inc'
FILES = {
    'graph': ('VAD/graph_configurations.plist', '9b3f78432d9bdd06f582fd1ee6c4241ede08e3af23d3afa13043427434af0003'),
    'haptic': ('Haptics/hapticengineconfig.plist', '9b76089dd93224e87f76b2b3ff5fb362780e1392b8847e621f2298a75521d311'),
}


def array(name, data):
    lines = [f'static const uint8_t {name}[] = {{']
    for i in range(0, len(data), 16):
        lines.append('    ' + ''.join(f'0x{b:02x},' for b in data[i:i+16]))
    return '\n'.join(lines + ['};', ''])


SPEAKER_GRAPHS = {
    'speaker_general': 'speaker_general',
    'speaker_movie': 'speaker_movie',
    'speaker_alarm': 'speaker_alarm',
    'speaker_measurement': 'speaker_measurement',
    'speaker_ringtone': 'speaker_ringtone',
    'speaker_raw': 'speaker_general',
    'speaker_siri': 'speaker_general',
    'speaker_echo_cancellation': 'speaker_general',
}

ACTUATOR_DSPG = b"""graphName d42_actuator_general

; I/O

in in
out out

; Formats

format inputFormat (48000 2)

; Wires

wire (in 0) (out 0) inputFormat
"""

SPEAKER_DSPG = b"""graphName d42_speaker_general

; I/O

in in
out out

; Boxes

box NFP nfnp 1 1
box AUVolume (aufx voli appl) 1 1
box AUSpeakerProtectionV3 (aufx spp3 appl) 1 1

; Formats

format inputFormat (48000 2)
format outputFormat (48000 2)

; Wires

wire (in 0) (NFP 0) inputFormat
wire (NFP 0) (AUVolume 0) inputFormat
wire (AUVolume 0) (AUSpeakerProtectionV3 0) inputFormat
wire (AUSpeakerProtectionV3 0) (out 0) outputFormat

; Properties

property acst in
wireGraphProperty acst (AUVolume 64003 0 0)

property thmd in
wireGraphProperty thmd (AUVolume 64001 0 0)

property byvl
wireGraphProperty byvl (AUVolume 21 0 0)

property spby
wireGraphProperty spby (AUSpeakerProtectionV3 21 0 0)

property sppe
wireGraphProperty sppe (AUSpeakerProtectionV3 64004 0 0)

property cpms
wireGraphProperty cpms (AUSpeakerProtectionV3 64008 0 0)

property sido
wireGraphProperty sido (AUSpeakerProtectionV3 64005 0 0)

; Parameters

param vugd 0
wireGraphParam vugd (AUVolume 1601402742 0 0)
"""


def _mic_passthrough_dspg(name: str) -> bytes:
    """Clean 4->1 passthrough mic graph without AUFIRFilter (firi calibration
    is absent on PLJ110 and fails AudioUnitInitialize with -10875)."""
    return f"""graphName {name}

; I/O

in in
out out

; Formats

format inputFormat (48000 4)
format outputFormat (48000 1)

; Wires

wire (in 0) (out 0) outputFormat
""".encode("ascii")


MIC_DSPG_GRAPHS = (
    ('bottom_mic_dspg', 'd42_bottom_mic_general'),
    ('back_mic_dspg', 'd42_back_mic_general'),
    ('front_mic_dspg', 'd42_front_mic_general'),
    ('bottom_mic2_dspg', 'd42_bottom_mic2_general'),
)


def augment_graph_plist(data):
    doc = plistlib.loads(data)
    common = doc.setdefault('CommonData', {})
    if common.get('tuningFilePrefix') == 'd42':
        common['tuningFilePrefix'] = 'd42_'
    cfgs = doc.setdefault('Configurations', {})
    cfgs.setdefault('actuator_general', {
        'austrip': 'actuator_general',
        'busChannelCounts': [[2, 2]],
        'chainType': 'dflt',
        'graph': 'actuator_general',
    })
    for key, austrip in SPEAKER_GRAPHS.items():
        cfgs.setdefault(key, {
            'austrip': austrip,
            'busChannelCounts': [[2, 2]],
            'chainType': 'sprt',
            'graph': 'speaker_general',
        })
    return plistlib.dumps(doc, fmt=plistlib.FMT_BINARY, sort_keys=True)


def main():
    root = Path(os.environ.get('PLJ110_SYSTEM27', '/tmp/x9sysos')) / 'Library/Audio/Tunings/D421'
    parts = []
    for key, (name, expected) in FILES.items():
        path = root / name
        if not path.exists() and HEADER.is_file():
            import re
            section = HEADER.read_text().split(f'plj110_tuning_{key}[] = {{', 1)[1].split('};', 1)[0]
            data = bytes(int(x, 16) for x in re.findall(r'0x([a-f0-9]{2}),', section))
            if not isinstance(plistlib.loads(data), dict):
                raise ValueError(f'24A446 cached tuning invalid: {name}')
        else:
            data = path.read_bytes()
            digest = hashlib.sha256(data).digest()
            if digest.hex() != expected or not isinstance(plistlib.loads(data), dict):
                raise ValueError(f'24A446 tuning mismatch: {name}')
        if key == 'graph':
            data = augment_graph_plist(data)
        digest = hashlib.sha256(data).digest()
        parts.extend([array('plj110_tuning_'+key, data), array('plj110_tuning_'+key+'_sha', digest)])
    for key, data in (('actuator_dspg', ACTUATOR_DSPG), ('speaker_dspg', SPEAKER_DSPG)):
        digest = hashlib.sha256(data).digest()
        parts.extend([array('plj110_tuning_'+key, data), array('plj110_tuning_'+key+'_sha', digest)])
    for key, name in MIC_DSPG_GRAPHS:
        data = _mic_passthrough_dspg(name)
        digest = hashlib.sha256(data).digest()
        parts.extend([array('plj110_tuning_'+key, data), array('plj110_tuning_'+key+'_sha', digest)])
    content = ''.join(parts)
    if not HEADER.exists() or HEADER.read_text() != content:
        HEADER.write_text(content)


if __name__ == '__main__':
    main()
