"""App, file and drive icons: a soft square ("squircle") with a two-colour gradient and one large, mostly white glyph.

APPS[name] = (from, to, glyph on a 64 grid, glyph on a 16 grid)      the second glyph is for 16 and 24 px
FILES[kind] = the same for things in Files; they have their own outline (folder, page, drive), not the app tile
app(name, size), item(kind, size), letter(name, size) return an svg element.
"""
import math
import zlib

W = '#FFFFFF'


def st(d, w, col=W, o=1):
    return f'<path d="{d}" fill="none" stroke="{col}" stroke-width="{w}" stroke-linecap="round" stroke-linejoin="round"{f" opacity={chr(34)}{o}{chr(34)}" if o != 1 else ""}/>'


def fl(d, col=W, o=1):
    return f'<path d="{d}" fill="{col}"{f" opacity={chr(34)}{o}{chr(34)}" if o != 1 else ""}/>'


def rr(x, y, w, h, r, col=W, o=1):
    return f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{r}" fill="{col}"{f" opacity={chr(34)}{o}{chr(34)}" if o != 1 else ""}/>'


def ci(x, y, r, col=W, o=1):
    return f'<circle cx="{x}" cy="{y}" r="{r}" fill="{col}"{f" opacity={chr(34)}{o}{chr(34)}" if o != 1 else ""}/>'


def squircle(s, n=4.6):
    """The tile: a superellipse over the whole square."""
    h, pts = s / 2, []
    for k in range(64):
        a = 2 * math.pi * k / 64
        x, y = math.cos(a), math.sin(a)
        pts.append((h + h * math.copysign(abs(x) ** (2 / n), x), h + h * math.copysign(abs(y) ** (2 / n), y)))
    return 'M' + 'L'.join(f'{x:.2f} {y:.2f}' for x, y in pts) + 'z'


def gear(c, ro, ri, hole, teeth=8):
    pts = []
    for k in range(teeth):
        for r, off in ((ri, -.30), (ro, -.19), (ro, .19), (ri, .30)):
            a = 2 * math.pi * (k + off) / teeth - math.pi / 2
            pts.append(f'{c + r * math.cos(a):.2f} {c + r * math.sin(a):.2f}')
    return f'<path fill-rule="evenodd" stroke="{W}" stroke-width="{ro / 10:.2f}" stroke-linejoin="round" fill="{W}" d="M{"L".join(pts)}zM{c - hole} {c}a{hole} {hole} 0 1 0 {2 * hole} 0a{hole} {hole} 0 1 0 {-2 * hole} 0z"/>'


def bars(xs, hs, c, w, col=W):
    return ''.join(st(f'M{x} {c - h / 2}v{h}', w, col) for x, h in zip(xs, hs))


PAGE = 'M20 12h16l10 10v26a4 4 0 0 1-4 4H22a4 4 0 0 1-4-4V16a4 4 0 0 1 4-4z'
# The system's logo, on a 12 grid
CAT = '<path transform="{}" fill-rule="evenodd" fill="#FFFFFF" d="M0.5 6C0.5 4.5 1 2.875 1.75 1.562Q2.062 1.062 2.562 1.5L3.812 2.562Q4.5 2.375 5.25 2.625L6.188 1.812Q6.75 1.375 6.938 2C7.188 2.812 7.25 3.375 7.162 4C8.125 2.938 10.938 2.788 11.375 4.862A5.5 5.5 0 0 1 3.938 11.1A0.562 0.562 0 0 1 4.362 10.062A4.375 4.375 0 0 0 9.15 9.037A0.325 0.325 0 0 0 8.675 8.588A3.725 3.725 0 0 1 4.85 9.537C4.362 9.35 3.85 9.188 3.438 9.662C2.875 10.375 2.275 10.137 1.613 9.312A5.5 5.5 0 0 1 0.5 6ZM1.913 5.25a1.025 1.025 0 1 0 2.05 0a1.025 1.025 0 1 0 -2.05 0ZM4.825 5.188a0.8 0.8 0 1 0 1.6 0a0.8 0.8 0 1 0 -1.6 0Z"/>'
APPS = {
 'Files': ('#FFC24A', '#F58A1F',
    fl('M13 21a4.5 4.5 0 0 1 4.5-4.5h8.7a4 4 0 0 1 2.9 1.2l3.3 3.3h14.1A4.5 4.5 0 0 1 51 25.5V30H13z', o=.62) + fl('M13 28.5h38v14.5a4.5 4.5 0 0 1-4.5 4.5h-29A4.5 4.5 0 0 1 13 43z'),
    fl('M3 5a1 1 0 0 1 1-1h2.8L8.3 5.5H12a1 1 0 0 1 1 1V7H3z', o=.7) + fl('M3 7h10v4a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1z')),
 'Terminal': ('#4A566E', '#1C222D', st('M17 21l11 11-11 11', 5.6) + st('M34 43.5h13', 5.6, '#6FE3A5'), st('M4 5l3 3-3 3', 1.7) + st('M8.7 11.2h3.3', 1.7, '#6FE3A5')),
 'Editor': ('#5FB4F7', '#2C6BE0',
    '<g transform="rotate(45 32 32)">' + rr(26.5, 7, 11, 8, 3, o=.62) + rr(26.5, 17, 11, 23, 0) + fl('M26.5 42h11l-4.2 8.3a1.5 1.5 0 0 1-2.6 0z') + '</g>' + st('M37 49.5h12', 5, o=.62),
    '<g transform="rotate(45 8 8)">' + rr(6.4, 1.6, 3.2, 8.4, .8) + fl('M6.4 10.8h3.2L8 14z') + '</g>' + st('M10 12.2h2.5', 1.5, o=.7)),
 'Lara': ('#45D3C4', '#1E86C8',
    ci(32, 32, 19.5) + st('M12.5 32h39', 3, '#2BA6C6') + '<ellipse cx="32" cy="32" rx="8.5" ry="19.5" fill="none" stroke="#2BA6C6" stroke-width="3"/>',
    ci(8, 8, 5) + st('M3 8h10', 1, '#2BA6C6') + '<ellipse cx="8" cy="8" rx="2.2" ry="5" fill="none" stroke="#2BA6C6" stroke-width="1"/>'),
 'Task Manager': ('#E46BC4', '#8A3FD1', st('M11 34h8.5l5.5-14.5 9.5 26 6.5-17 3 5.5h9', 5.2), st('M2.8 8.5h2L6.5 4.8l3 7L11 8.5h2.2', 1.6)),
 'KeyApp': ('#8E7BF2', '#4F46C8',
    '<circle cx="24" cy="24" r="8.7" fill="none" stroke="#FFFFFF" stroke-width="6.5"/>' + st('M31 31l17.5 17.5M40 40l6-6', 6),
    '<circle cx="5.8" cy="5.8" r="2.3" fill="none" stroke="#FFFFFF" stroke-width="1.7"/>' + st('M7.7 7.7l4.5 4.5M10 10l1.8-1.8', 1.6)),
 'Settings': ('#8793A8', '#4B5568', gear(32, 20.5, 15, 6.8), gear(8, 5.4, 3.8, 1.7)),
 'Software': ('#5FD38A', '#17935C', st('M32 13v21M22.5 25.5L32 35l9.5-9.5', 5.4) + st('M14.5 39v5a6 6 0 0 0 6 6h23a6 6 0 0 0 6-6v-5', 5.4), st('M8 3.2v5.3M5.5 6.3L8 8.8l2.5-2.5', 1.6) + st('M3.5 10.3v1.2a1 1 0 0 0 1 1h7a1 1 0 0 0 1-1v-1.2', 1.6)),
 'Calculator': ('#FF9F5A', '#EC5B2E', st('M22 15.5v12M16 21.5h12M36 21.5h12M17.7 37.7l8.6 8.6M26.3 37.7l-8.6 8.6M36 38.5h12M36 46h12', 4.6), st('M5.3 3.8v3M3.8 5.3h3M9.2 5.3h3M4.2 9.7l2.2 2.2M6.4 9.7l-2.2 2.2M9.2 9.7h3M9.2 11.9h3', 1.2)),
 'Paint': ('#FF86B0', '#D63C8A',
    fl('M32 12.5c-11.5 0-20.5 8-20.5 18.8C11.5 42.5 20.5 51.5 31 51.5c3.6 0 5.4-2.2 5.4-4.7 0-3.3-2.6-4.2-2.6-6.9 0-2.4 1.9-3.9 4.5-3.9h5.2c5.3 0 9-3.3 9-8.8C52.5 18.5 43 12.5 32 12.5z') + ci(20.5, 32, 3.6, '#4C8DF0') + ci(25, 22, 3.6, '#F5A524') + ci(36, 19.8, 3.6, '#2FB57C') + ci(45, 26, 3.6, '#D63C8A'),
    fl('M8 3C5.1 3 2.9 5 2.9 7.8S5.2 13 7.8 13c.9 0 1.4-.6 1.4-1.3 0-.8-.6-1-.6-1.7 0-.6.5-1 1.1-1h1.3c1.3 0 2.2-.8 2.2-2.2C13.2 4.5 10.8 3 8 3z') + ci(5.6, 6.8, 1, '#4C8DF0') + ci(8.5, 5.2, 1, '#F5A524')),
 'Help': ('#4FC3F7', '#1D7FD6', st('M23.5 24.5a8.5 8.5 0 1 1 12.8 7.3c-3.2 1.9-4.3 3.7-4.3 7', 5.8) + ci(32, 48, 3.5), st('M5.9 6a2.1 2.1 0 1 1 3.2 1.8C8.3 8.3 8 8.7 8 9.6', 1.6) + ci(8, 12, 1)),
 'Video': ('#8F7BFF', '#5A36D6', f'<path d="M24.5 19.5v25L46 32z" fill="{W}" stroke="{W}" stroke-width="6" stroke-linejoin="round"/>', f'<path d="M6.2 5v6l5-3z" fill="{W}" stroke="{W}" stroke-width="1.6" stroke-linejoin="round"/>'),
 'Music': ('#C46A86', '#6E2F5E', ci(28.5, 34, 18.5) + ''.join(f'<circle cx="28.5" cy="34" r="{r}" fill="none" stroke="#C79AB1" stroke-width="1.6"/>' for r in (14.8, 11.2)) + ci(28.5, 34, 7.4, '#A34C72') + ci(28.5, 34, 2.2) + st('M51 15.5v14L42.5 40.5', 4.2, '#F6D28A') + ci(51, 14.5, 4.2, '#F6D28A'), ci(7.2, 8.5, 4.9) + ci(7.2, 8.5, 1.9, '#A34C72') + st('M13 3.6v3.9l-2.4 3', 1.3, '#F6D28A')),
 'Photos': ('#58C7F3', '#2F7DE1', 'CLIP' + ci(44, 20, 6.5, '#FFE08A') + fl('M-2 52l20-23.5a3 3 0 0 1 4.6 0L38 47v20H-2z') + fl('M24 58l16-18a3 3 0 0 1 4.5 0L68 66v2H24z', '#D3ECFB'),
    'CLIP' + ci(11, 5, 1.7, '#FFE08A') + fl('M-1 13l5.2-6a1 1 0 0 1 1.5 0L12 14.5V17H-1z') + fl('M7 13.5l3.2-3.6a.8.8 0 0 1 1.2 0L17 16v1H7z', '#D3ECFB')),
 'Archiver': ('#D79A6B', '#9A5A35', rr(12, 15, 40, 11, 3.5) + fl('M15 29.5h34V45a4.5 4.5 0 0 1-4.5 4.5h-25A4.5 4.5 0 0 1 15 45z', o=.9) + rr(25.5, 34, 13, 5, 2.5, '#9A5A35'), rr(2.9, 3.6, 10.2, 3, .9) + fl('M3.7 7.5h8.6V11.5a1 1 0 0 1-1 1H4.7a1 1 0 0 1-1-1z', o=.9) + rr(6.4, 8.7, 3.2, 1.3, .600, '#9A5A35')),
 'Notes': ('#FFD75E', '#F2A413', rr(16, 13, 32, 38, 5) + fl('M16 18a5 5 0 0 1 5-5h22a5 5 0 0 1 5 5v4H16z', '#C9720A') + st('M23.5 30.5h17M23.5 37.5h17M23.5 44.5h9', 3.2, '#E09A1C'), rr(3.5, 3, 9, 10, 1.3) + fl('M3.5 4.3A1.3 1.3 0 0 1 4.8 3h6.4a1.3 1.3 0 0 1 1.3 1.3V5.5h-9z', '#C9720A') + st('M5.5 8h5M5.5 10.5h3', 1, '#E09A1C')),
 'Sticky Notes': ('#F9A8D4', '#D9568F', fl('M14 18.5a4.5 4.5 0 0 1 4.5-4.5h27a4.5 4.5 0 0 1 4.5 4.5V36L36 50H18.5a4.5 4.5 0 0 1-4.5-4.5z') + fl('M50 36H40.5a4.5 4.5 0 0 0-4.5 4.5V50z', '#B23A74', .75) + st('M22 24.5h20M22 32.5h11', 3.6, '#E77FB0'), fl('M3.2 4.3a1.1 1.1 0 0 1 1.1-1.1h7.4a1.1 1.1 0 0 1 1.1 1.1V9L9 12.8H4.3a1.1 1.1 0 0 1-1.1-1.1z') + fl('M12.8 9h-2.7A1.1 1.1 0 0 0 9 10.1v2.7z', '#B23A74', .75)),
 'Calendar': ('#FFFFFF', '#EDF0F6', 'CLIP' + rr(0, 0, 64, 21, 0, '#EF5B5B') + ''.join(rr(14 + 13.5 * k, 28 + 11.5 * r, 9, 8, 2.6, '#EF5B5B' if (k, r) == (1, 1) else '#A9B4C6') for r in range(2) for k in range(3)), 'CLIP' + rr(0, 0, 16, 5.5, 0, '#EF5B5B') + ''.join(rr(3.5 + 3.5 * k, 7.2 + 3 * r, 2.2, 2, .5, '#EF5B5B' if (k, r) == (1, 1) else '#94A0B5') for r in range(2) for k in range(3))),
 'Clock': ('#3E4C68', '#161C29', ci(32, 32, 20) + st('M32 32V19.5M32 32l8.5 5', 4, '#232C3E') + ci(32, 32, 3, '#EF5B5B'), ci(8, 8, 5.2) + st('M8 8V5M8 8l2.2 1.4', 1.2, '#232C3E')),
 'Camera': ('#6D7A92', '#2C3445', fl('M12 24a5 5 0 0 1 5-5h5l3-4.5h14l3 4.5h5a5 5 0 0 1 5 5v20a5 5 0 0 1-5 5H17a5 5 0 0 1-5-5z') + ci(32, 33.5, 9.5, '#3D475B') + ci(32, 33.5, 5, '#6FB6F2'), fl('M2.9 6a1.2 1.2 0 0 1 1.2-1.2h1.4l.8-1.3h3.4l.8 1.3h1.4A1.2 1.2 0 0 1 13.1 6v5.2a1.2 1.2 0 0 1-1.2 1.2H4.1a1.2 1.2 0 0 1-1.2-1.2z') + ci(8, 8.5, 2.2, '#3D475B')),
 'Capture': ('#4DD6B0', '#128C86', st('M15 24v-4a5 5 0 0 1 5-5h4M40 15h4a5 5 0 0 1 5 5v4M49 40v4a5 5 0 0 1-5 5h-4M24 49h-4a5 5 0 0 1-5-5v-4', 5) + ci(32, 32, 7.5), st('M3.5 6V4.5a1 1 0 0 1 1-1H6M10 3.5h1.5a1 1 0 0 1 1 1V6M12.5 10v1.5a1 1 0 0 1-1 1H10M6 12.5H4.5a1 1 0 0 1-1-1V10', 1.5) + ci(8, 8, 2)),
 'Voice Recorder': ('#FF7B6B', '#D92F3F', bars((14, 23, 32, 41, 50), (8, 22, 34, 18, 8), 32, 5.2), bars((3.5, 6.5, 9.5, 12.5), (2, 7, 4.5, 1.5), 8, 1.6)),
 'Disks': ('#7FA6D9', '#3C5F9E', rr(13, 15, 38, 15.5, 4.5) + rr(13, 33.5, 38, 15.5, 4.5) + ci(43, 22.7, 2.6, '#3FB27F') + ci(43, 41.2, 2.6, '#F2A413') + st('M20.5 22.7h10M20.5 41.2h10', 3.2, '#8FA9CF'), rr(3, 3.5, 10, 4, 1.1) + rr(3, 8.5, 10, 4, 1.1) + ci(10.9, 5.5, .8, '#3C5F9E') + ci(10.9, 10.5, .8, '#3C5F9E')),
 'PDF': ('#FF6F61', '#C92A3B', fl('M22 11.5h14L47.5 23v25a4.5 4.5 0 0 1-4.5 4.5H22a4.5 4.5 0 0 1-4.5-4.5V16a4.5 4.5 0 0 1 4.5-4.5z') + fl('M36 11.5V20a3 3 0 0 0 3 3h8.5z', '#C92A3B', .55) + st('M24.5 31h16M24.5 38h16M24.5 45h8', 3.4, '#DC4450'), fl('M5.3 2.9h3.9l3.5 3.5v5.7a1.1 1.1 0 0 1-1.1 1.1H5.3a1.1 1.1 0 0 1-1.1-1.1V4a1.1 1.1 0 0 1 1.1-1.1z') + st('M6.2 8h4M6.2 10.5h2.5', 1, '#DC4450')),
 'Media codecs': ('#4FB9F5', '#3558D6', rr(11, 15, 42, 34, 6) + ''.join(rr(x, y, 4.6, 5, 1.6, '#3F7FE3') for x in (14, 45.4) for y in (19, 29.5, 40)) + '<path d="M28 25.5v13l11-6.5z" fill="#3F6FE0" stroke="#3F6FE0" stroke-width="3.5" stroke-linejoin="round"/>',
    rr(2.5, 3.5, 11, 9, 1.6) + '<path d="M6.6 6v4l3.4-2z" fill="#3F6FE0" stroke="#3F6FE0" stroke-width="1.1" stroke-linejoin="round"/>'),
 'Contacts': ('#FFFFFF', '#E9EDF5',
    'CLIP' + ''.join(rr(53, y, 14, 10, 3, col) for col, y in (('#C98FB0', 15), ('#6CC4BE', 27), ('#F2B84B', 39))) + ci(29, 25, 10, '#4F6690') + fl('M11 52c0-22 36-22 36 0z', '#4F6690'),
    'CLIP' + ''.join(rr(13.2, y, 4, 2.6, .8, col) for col, y in (('#C98FB0', 3.75), ('#6CC4BE', 6.75), ('#F2B84B', 9.75))) + ci(7.2, 6, 2.6, '#4F6690') + fl('M2.7 13c0-5.6 9-5.6 9 0z', '#4F6690')),
 'Mail': ('#5CC8FF', '#3D6FE8', '<path d="M11 25V11.500a1 1 0 0 1 1.700-.7L23 20h18l10.300-9.200a1 1 0 0 1 1.700.7V46a5 5 0 0 1-5 5H16a5 5 0 0 1-5-5z" fill="#FFFFFF"/><path d="M13.500 27L32 40l18.500-13" fill="none" stroke="#4C9AEF" stroke-width="4.2" stroke-linecap="round" stroke-linejoin="round"/>', '<path d="M2.500 6V2.800a.3.3 0 0 1 .5-.2L6 5h4l3-2.400a.3.3 0 0 1 .5.2V12a1 1 0 0 1-1 1h-9a1 1 0 0 1-1-1z" fill="#FFFFFF"/><path d="M3.300 7L8 10.300 12.700 7" fill="none" stroke="#4C9AEF" stroke-width="1.3" stroke-linecap="round" stroke-linejoin="round"/>'),
 'Installer': ('#E3A8CB', '#A9578C', CAT.format('translate(7.500 8.500) scale(4.1)'), CAT.format('translate(1.900 2.100) scale(1.020)')),
 'Search': ('#7A8CAB', '#3D4B66', '<circle cx="28" cy="28" r="12.5" fill="none" stroke="#FFFFFF" stroke-width="6"/>' + st('M38 38l12 12', 6.5), '<circle cx="7" cy="7" r="3" fill="none" stroke="#FFFFFF" stroke-width="1.6"/>' + st('M9.4 9.4l3.2 3.2', 1.7)),
 'Trash': ('#A7B3C6', '#66748D', st('M14 20.5h36', 4.8) + st('M26 19.5v-3a3.5 3.5 0 0 1 3.5-3.5h5a3.5 3.5 0 0 1 3.5 3.5v3', 4) + fl('M17.5 25.5h29l-1.9 21.3a5 5 0 0 1-5 4.5H24.4a5 5 0 0 1-5-4.5z') + st('M27.5 32.5v11.5M36.5 32.5v11.5', 3.2, '#7C899F'), st('M3.5 5h9M6.5 4.7V3.5h3v1.2', 1.3) + fl('M4.2 6.5h7.6l-.5 5.6a1.2 1.2 0 0 1-1.2 1.1H5.9a1.2 1.2 0 0 1-1.2-1.1z')),
}
APPS['System Settings'] = APPS['Settings']; APPS['Updates'] = APPS['Software']
LETTERS = (('#6FA8F5', '#3A62CF'), ('#5CCFA0', '#1D8A70'), ('#F7A35C', '#D95F30'), ('#F08AB5', '#C2417E'), ('#A08BF5', '#5E45C9'), ('#7C8CA6', '#46546C'))


def _id(*what):
    """The same icon always gets the same gradient id, so equal rows are equal text."""
    return f'i{zlib.crc32(repr(what).encode()):x}'


def _svg(size, box, defs, body):
    return f'<svg aria-hidden="true" width="{size}" height="{size}" viewBox="0 0 {box} {box}" style="flex: none; display: block"><defs>{defs}</defs>{body}</svg>'


def _grad(a, b, i, box):
    return f'<linearGradient id="{i}" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="{box}" y2="{box}"><stop offset="0" stop-color="{a}"/><stop offset="1" stop-color="{b}"/></linearGradient>'


def app(name, size):
    a, b, big, small = APPS[name]
    return _tile(a, b, small if size <= 24 else big, 16 if size <= 24 else 64, size)


def _tile(a, b, g, box, size):
    i = _id(a, b, g, size)
    p = squircle(box)
    clip = f'<clipPath id="{i}c"><path d="{p}"/></clipPath>' if g.startswith('CLIP') else ''
    if clip:
        g = f'<g clip-path="url(#{i}c)">{g[4:]}</g>'
    return _svg(size, box, _grad(a, b, i, box) + clip, f'<path d="{p}" fill="url(#{i})"/>{g}')


def letter(name, size):
    """An app without an icon: its first letter; the colour follows from its id, so it stays the same."""
    a, b = LETTERS[sum(map(ord, name)) % len(LETTERS)]
    return _tile(a, b, _letter(name[0].upper()), 64, size)


def letter_glyph(c, size):
    return _svg(size, 64, '', _letter(c))


def _letter(c):
    return f'<text x="32" y="45.5" text-anchor="middle" font-family="JetBrains Mono" font-weight="700" font-size="38" fill="{W}">{c}</text>'


# ---- files, folders, drives: (from, to, glyph 64, glyph 16) on their own outline ----
FOLDER = (fl('M6 17a6 6 0 0 1 6-6h12.5a5 5 0 0 1 3.6 1.5l4 4H52a6 6 0 0 1 6 6V30H6z', 'BACK') + fl('M6 25h52v22a6 6 0 0 1-6 6H12a6 6 0 0 1-6-6z', 'GRAD'),
          fl('M1.5 4a1.3 1.3 0 0 1 1.3-1.3h3.1L7.5 4.3h5.7a1.3 1.3 0 0 1 1.3 1.3V8h-13z', 'BACK') + fl('M1.5 6.3h13v5.7a1.3 1.3 0 0 1-1.3 1.3H2.8A1.3 1.3 0 0 1 1.5 12z', 'GRAD'))
SHEET = (fl('M17 4h20l16 16v34a6 6 0 0 1-6 6H17a6 6 0 0 1-6-6V10a6 6 0 0 1 6-6z', 'GRAD') + fl('M37 4v11a5 5 0 0 0 5 5h11z', W, .5),
         fl('M4 1h5l4 4v8.7A1.3 1.3 0 0 1 11.7 15H4a1.3 1.3 0 0 1-1.3-1.3V2.3A1.3 1.3 0 0 1 4 1z', 'GRAD') + fl('M9 1v2.9A1.1 1.1 0 0 0 10.1 5H13z', W, .55))
DRIVE = (rr(5, 14, 54, 36, 8, 'GRAD') + rr(5, 34, 54, 16, 8, W, .28), rr(1, 3.5, 14, 9, 2, 'GRAD') + rr(1, 8.5, 14, 4, 1.6, W, .3))
FY, FB = ('#FFD067', '#F5A32B'), '#E58A17'
_g = lambda s, dy=0: f'<g transform="translate({(64 - 64 * s) / 2:.2f} {(64 - 64 * s) / 2 + dy:.2f}) scale({s})">'
glyph = lambda name, s, dy: _g(s, dy) + APPS[name][2].replace('CLIP', '') + '</g>'
FILES = {
 'folder': (FOLDER, *FY, '', ''),
 'documents': (FOLDER, *FY, st('M22 35h20M22 43h12', 4.4), st('M5.5 8.6h5M5.5 10.9h3', 1.2)),
 'downloads': (FOLDER, *FY, st('M32 31v15M25.5 40l6.5 6.5 6.5-6.5', 4.4), st('M8 7.9v3.5M6.3 9.9L8 11.6l1.7-1.7', 1.2)),
 'pictures': (FOLDER, *FY, ci(41.5, 34, 3.4) + fl('M18 47.5l8.5-11a2 2 0 0 1 3.2 0l5 6.5 2.7-3a2 2 0 0 1 3 0l6.6 7.5z'), fl('M4.5 11.9l2.2-3.2a.6.6 0 0 1 1 0l2.8 3.2z') + ci(10.4, 8.7, .9)),
 'music': (FOLDER, *FY, st('M29 44.5V33l11-2.5v11.5', 3.4) + ci(26, 44.5, 3.7) + ci(37, 42, 3.7), st('M7 11.2V8.2l3-.7v3', 1) + ci(6.2, 11.2, 1.1) + ci(9.2, 10.5, 1.1)),
 'videos': (FOLDER, *FY, f'<path d="M28.5 33.5v11l9-5.5z" fill="{W}" stroke="{W}" stroke-width="4" stroke-linejoin="round"/>', fl('M6.5 7.7v4.2L10 9.8z')),
 'text': (SHEET, '#7DB9F7', '#3F7FE0', st('M21 31h22M21 39.5h22M21 48h13', 4.4), st('M5.3 7.7h5.3M5.3 10h5.3M5.3 12.3h3', 1.1)),
 'code': (SHEET, '#6B7B96', '#3A475E', st('M26 31l-7.5 8.5L26 48M38 31l7.5 8.5L38 48', 4.6), st('M6.6 7.6L4.9 9.8l1.7 2.2M9.2 7.6l1.7 2.2-1.7 2.2', 1.1)),
 'image': (SHEET, '#5CCFA0', '#219573', ci(41, 31, 4) + fl('M17.5 50l10-13.5a2.4 2.4 0 0 1 3.9 0l5.6 7.5 2.6-2.8a2.4 2.4 0 0 1 3.5 0L48 46.5V50z'), fl('M4.2 13l2.6-4a.7.7 0 0 1 1.2 0l1.3 2 .6-.6a.7.7 0 0 1 1 0L12 12v1z') + ci(10.3, 7.5, 1)),
 'audio': (SHEET, '#FF8DA4', '#DE4470', st('M27.5 47V31.5l13-3v14.5', 3.8) + ci(23.8, 47, 4.6) + ci(36.8, 43, 4.6), st('M6.9 12V7.9l3.4-.8v4', 1.1) + ci(6, 12, 1.3) + ci(9.4, 11.1, 1.3)),
 'video': (SHEET, '#A08BF5', '#6243D4', f'<path d="M27 33v14l11.5-7z" fill="{W}" stroke="{W}" stroke-width="5" stroke-linejoin="round"/>', fl('M6 7.2v5.3l4.4-2.65z')),
 'archive': (SHEET, '#D9A379', '#9F623C', ''.join(rr(26 + 6 * (k % 2), 24 + 5 * k, 6, 5, 0) for k in range(4)) + rr(25.5, 45, 13, 9, 2.5), ''.join(rr(6.3 + 1.5 * (k % 2), 5.5 + 1.5 * k, 1.5, 1.5, 0) for k in range(3)) + rr(6.2, 10.6, 3.2, 2.7, .600)),
 'package': (SHEET, '#7ED39A', '#2A9A62', st('M32 28v15M25 36.5l7 7 7-7', 4.4) + st('M20.5 51h23', 4.4), st('M7.9 6.5v3.8M6 8.7l1.9 1.9 1.9-1.9M5.4 12.7h5', 1.1)),
 'pdf': (SHEET, '#FF7E70', '#CF3444', f'<text x="32" y="47" text-anchor="middle" font-family="JetBrains Mono" font-weight="700" font-size="17.5" fill="{W}">PDF</text>', st('M5.6 12.5V7.5h2.3a1.6 1.6 0 0 1 0 3.2H5.6', 1.2)),
 'unknown': (SHEET, '#A7B3C6', '#6D7B93', '', ''),
 'drive': (DRIVE, '#8FA3C2', '#4F648A', ci(49, 42, 2.8, '#7FF0B2') + st('M14 42h14', 3.6, o=.85), ci(12.4, 10.5, .9, '#7FF0B2') + st('M3.6 10.5h3.2', 1)),
 'usb': ((rr(20, 4, 24, 16, 3, '#C9D2E0') + rr(26, 9, 4, 5, 1, '#6D7B93') + rr(34, 9, 4, 5, 1, '#6D7B93') + rr(14, 18, 36, 42, 8, 'GRAD'), rr(5, 1, 6, 4.5, .8, '#B4BFD0') + rr(3.5, 4.7, 9, 10.3, 2, 'GRAD')), '#5CC8C0', '#1F8794', st('M32 30v18M26.5 36l5.5-6 5.5 6', 4), st('M8 7.5v5M6.3 9L8 7.2 9.7 9', 1.1)),
 'network': (DRIVE, '#6FBDF0', '#2F74C9', ci(49, 42, 2.8, '#FFFFFF') + st('M14 42h14', 3.6, o=.85), ci(12.4, 10.5, .9) + st('M3.6 10.5h3.2', 1)),
}


def item(kind, size):
    (big, small), a, b, g, g16 = FILES[kind]
    i, box = _id(kind, size), 16 if size <= 24 else 64
    shape = (small if size <= 24 else big).replace('GRAD', f'url(#{i})').replace('BACK', FB)
    return _svg(size, box, _grad(a, b, i, box), shape + (g16 if size <= 24 else g))
