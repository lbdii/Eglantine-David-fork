#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes src/yuzu/home/french.json from dist/languages/fr.ts and tools/french_extra.json:
the French words of the interface, inside the program and with no Qt tool to run."""
import json, pathlib
import xml.etree.ElementTree as E
root = pathlib.Path(__file__).resolve().parent.parent
out = {}
for context in E.parse(root / 'dist/languages/fr.ts').getroot().iter('context'):
    words = {}
    for m in context.iter('message'):
        t = m.find('translation')
        if t is None or t.get('type') in ('unfinished', 'vanished', 'obsolete'):
            continue
        forms = [''.join(f.itertext()) for f in t.findall('numerusform')]
        text = forms if forms else ''.join(t.itertext())
        if (all(forms) if forms else text.strip()):
            words[''.join(m.find('source').itertext())] = text
    if words:
        out[context.find('name').text] = words
out['*'] = json.loads((root / 'tools/french_extra.json').read_text('utf-8'))
(root / 'src/yuzu/home/french.json').write_text(
    json.dumps(out, ensure_ascii=False, separators=(',', ':'), sort_keys=True), 'utf-8')
print(sum(len(v) for v in out.values()), 'strings')
