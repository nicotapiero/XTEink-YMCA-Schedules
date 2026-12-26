#!/usr/bin/env python3
"""Turn the Cambridge YMCA schedule PDFs into 1-bit BMPs for the Xteink X3.

Usage:
  python3 convert.py                  # download from the YMCA site
  python3 convert.py file.pdf ...     # convert local PDFs instead
"""
import argparse
import re
import subprocess
import tempfile
from html import unescape
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import quote, urljoin, urlsplit, urlunsplit
from urllib.request import Request, urlopen

from PIL import Image, ImageChops, ImageDraw, ImageFont, ImageOps

PAGE = "https://www.cambridgeymca.org/our-y/hours-schedules/"
WIDTH, HEIGHT, MARGIN = 792, 528, 10  # native X3 screen, hidden edge


class PdfLinks(HTMLParser):
    def __init__(self):
        super().__init__()
        self.links = []

    def handle_starttag(self, tag, attrs):
        href = dict(attrs).get("href") or ""
        if tag == "a" and urlsplit(href).path.lower().endswith(".pdf"):
            url = urljoin(PAGE, href)
            if url not in self.links:
                self.links.append(url)


def fetch(url):
    parts = urlsplit(url)
    url = urlunsplit(parts._replace(path=quote(parts.path, safe="/%")))
    req = Request(url, headers={"User-Agent": "Mozilla/5.0 (schedule-fetcher)"})
    with urlopen(req, timeout=60) as response:
        return response.read()


def short_name(url):
    lower = url.rsplit("/", 1)[-1].lower()
    for key in ("pool", "basketball", "group"):
        if key in lower:
            return key
    return "".join(c for c in Path(lower).stem if c.isalnum())[:20]


# Black/white cutoff per schedule. Higher keeps faint text; lower turns
# shaded cells white.
THRESHOLDS = {"basketball": 210}
COLUMN_SPLIT = {"group"}  # also cut between Thursday and Friday
DPI = 200
DAYS = ("monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday")
TIME = re.compile(r"^\d{1,2}(:\d\d)?([ap]m?\b|-)", re.I)
WORD = re.compile(r'<word xMin="([\d.]+)" yMin="([\d.]+)" xMax="([\d.]+)" yMax="([\d.]+)">(.*?)</word>')


def page_words(pdf):
    """(x0, y0, x1, y1, text) for each word on page 1, in rendered pixels."""
    xml = subprocess.run(["pdftotext", "-f", "1", "-l", "1", "-bbox", str(pdf), "-"],
                         check=True, capture_output=True, text=True, errors="replace").stdout
    return [(*(float(v) * DPI / 72 for v in m[:4]), unescape(m[4]).strip())
            for m in WORD.findall(xml)]


def trim_box(page):
    return ImageChops.invert(page).point(lambda p: 255 if p > 15 else 0).getbbox()


def day_header(words):
    """The first word found for each day, on the highest row with 5+ days."""
    days = sorted((w for w in words if w[4].lower() in DAYS), key=lambda w: w[1])
    for first in days:
        row = {w[4].lower(): w for w in days if abs(w[1] - first[1]) < first[3] - first[1]}
        if len(row) >= 5:
            return row
    return None


def zoomed(page, words, name):
    """Larger views of page 1, cut using the positions of its own text."""
    row = day_header(words)
    if not row:
        print(f"{name}: no row of day names found, so no zoomed views")
        return []
    w, h = page.size
    tall = max(d[3] - d[1] for d in row.values())
    top = max(0, round(min(d[1] for d in row.values()) - tall / 2))
    base = min(h, round(max(d[3] for d in row.values()) + tall / 2))

    # Aim halfway down the listed times, then move to where the least text is cut.
    times = [(t[1] + t[3]) / 2 for t in words if t[1] > base and TIME.match(t[4])]
    middle = (min(times) + max(times)) / 2 if times else (base + h) / 2
    reach = int((h - base) * 0.12)
    split = min(range(int(middle) - reach, int(middle) + reach + 1),
                key=lambda y: (sum(t[1] < y < t[3] for t in words), abs(y - middle)))

    header = page.crop((0, top, w, base))
    lower = Image.new("L", (w, header.height + h - split), 255)
    lower.paste(header, (0, 0))
    lower.paste(page.crop((0, split, w, h)), (0, header.height))
    halves = [page.crop((0, 0, w, split)), lower]

    if name not in COLUMN_SPLIT or not {"thursday", "friday"} <= row.keys():
        return halves
    x = round((row["thursday"][0] + row["thursday"][2] + row["friday"][0] + row["friday"][2]) / 4)
    return [half.crop(box) for half in halves
            for box in ((0, 0, x, half.height), (x, 0, w, half.height))]


def views(page, words, name):
    """The trimmed page, followed by zoomed views if words are given."""
    page = page.convert("L")
    box = trim_box(page)
    if box:
        page = page.crop(box)
        words = [(x0 - box[0], y0 - box[1], x1 - box[0], y1 - box[1], t)
                 for x0, y0, x1, y1, t in words]
    return [page] + (zoomed(page, words, name) if words else [])


def to_screen(page, portrait, threshold):
    """Fit to the screen and return a 792x528 1-bit image."""
    size = (HEIGHT, WIDTH) if portrait else (WIDTH, HEIGHT)
    inner = (size[0] - 2 * MARGIN, size[1] - 2 * MARGIN)
    page = ImageOps.contain(page, inner, Image.LANCZOS)
    canvas = Image.new("L", size, 255)
    canvas.paste(page, ((size[0] - page.width) // 2, (size[1] - page.height) // 2))
    if portrait:  # the framebuffer is landscape; flip to 270 if upside down
        canvas = canvas.transpose(Image.Transpose.ROTATE_90)
    return canvas.point(lambda p: 255 if p > threshold else 0).convert("1", dither=Image.Dither.NONE)


def convert(pdf, name, out, portrait, threshold):
    made = []
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["pdftoppm", "-r", str(DPI), "-gray", "-png", str(pdf), f"{tmp}/p"], check=True)
        pages = sorted(Path(tmp).glob("p*.png"), key=lambda p: int(p.stem.split("-")[-1]))
        for png in pages:
            with Image.open(png) as page:
                words = page_words(pdf) if png == pages[0] else []  # zoom page 1 only
                cutoff = threshold or THRESHOLDS.get(name, 120)
                for view in views(page, words, name):
                    filename = f"{name}_{len(made) + 1}.bmp"
                    to_screen(view, portrait, cutoff).save(out / filename)
                    made.append(filename)
    return made


MENU = ("Pool", "Group Exercise", "Basketball", "Update")  # same order as in main.cpp


def write_menus(out, portrait):
    """A menu image per highlighted choice, plus the Wi-Fi status screens."""
    width, height = (HEIGHT, WIDTH) if portrait else (WIDTH, HEIGHT)
    font = ImageFont.load_default(size=48)
    names = []
    for selected in range(len(MENU)):
        menu = Image.new("L", (width, height), 255)
        draw = ImageDraw.Draw(menu)
        for i, label in enumerate(MENU):
            middle = height // 2 + round((i - (len(MENU) - 1) / 2) * 100)
            if i == selected:
                draw.rectangle((40, middle - 45, width - 40, middle + 45), fill=0)
            draw.text((width // 2, middle), label, font=font, anchor="mm",
                      fill=255 if i == selected else 0)
        if portrait:
            menu = menu.transpose(Image.Transpose.ROTATE_90)
        name = f"menu_{selected}.bmp"
        menu.convert("1", dither=Image.Dither.NONE).save(out / name)
        names.append(name)
    for name, message in (("updating.bmp", "Updating..."), ("failed.bmp", "Update failed")):
        screen = Image.new("L", (width, height), 255)
        ImageDraw.Draw(screen).text((width // 2, height // 2), message, font=font, anchor="mm", fill=0)
        if portrait:
            screen = screen.transpose(Image.Transpose.ROTATE_90)
        screen.convert("1", dither=Image.Dither.NONE).save(out / name)
        names.append(name)
    return names


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("pdfs", nargs="*", type=Path)
    parser.add_argument("--out", type=Path, default=Path("images"))
    parser.add_argument("--portrait", action="store_true")
    parser.add_argument("--threshold", type=int, help="0-255; overrides the per-schedule cutoffs")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as tmp:
        sources = [(p, short_name(p.name)) for p in args.pdfs]
        if not sources:
            parser_ = PdfLinks()
            parser_.feed(fetch(PAGE).decode("utf-8", "replace"))
            if not parser_.links:
                html = fetch(PAGE).decode("utf-8", "replace")
                print(f"Got {len(html)} characters:\n{html[:1500]}")
                raise SystemExit("No PDF links found; the page may have changed.")
            for i, url in enumerate(parser_.links):
                path = Path(tmp) / f"{i}.pdf"
                path.write_bytes(fetch(url))
                sources.append((path, short_name(url)))

        files, used = [], {}
        for pdf, name in sources:
            used[name] = used.get(name, 0) + 1
            if used[name] > 1:
                name = f"{name}{used[name]}"
            files += convert(pdf, name, args.out, args.portrait, args.threshold)

    menus = write_menus(args.out, args.portrait)

    # Remove pages from earlier runs, then list the current ones for the X3.
    for old in args.out.glob("*.bmp"):
        if old.name not in files + menus:
            old.unlink()
    (args.out / "manifest.txt").write_text("\n".join(files) + "\n")
    print(f"Wrote {len(files)} pages to {args.out}/")


if __name__ == "__main__":
    main()