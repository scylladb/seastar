#!/usr/bin/python3 -I
# Make a web site of the book's editions: a directory with a landing page,
# index.html, that links every edition found among those that
# tools/build-all.sh built, and lists its size. The directory can then be
# served by any web server, published on GitHub Pages with
# tools/publish-pages.sh, or copied into a larger site.
#
# Usage: site.py [--note HTML] [--repo OWNER/NAME] BUILD_DIR SITE_DIR
#
# SITE_DIR is replaced. The page says which commit the book was built from;
# with --repo, a GitHub repository that has that commit, it links to the
# commit there. --note adds a sentence of HTML after it, such as where the
# draft is being reviewed.
import argparse
import shutil
import subprocess
from datetime import date
from html import escape
from pathlib import Path

book = Path(__file__).resolve().parent.parent

def metadata(key):
    """A top-level string in metadata.yaml, such as the title."""
    for line in (book / 'metadata.yaml').read_text().splitlines():
        if line.startswith(key + ':'):
            return line.split(':', 1)[1].strip()
    return ''

def size(path):
    n = (sum(f.stat().st_size for f in path.rglob('*') if f.is_file())
         if path.is_dir() else path.stat().st_size)
    return f'{n / 1e6:.1f} MB' if n >= 1e6 else f'{round(n / 1e3)} kB'

def pages(path):
    info = subprocess.run(['pdfinfo', path], capture_output=True, text=True,
                          check=True).stdout
    return next(l.split()[1] for l in info.splitlines() if l.startswith('Pages:'))

# Each edition: its file (or directory) in BUILD_DIR, its name on the site,
# its title on the landing page, and a function that describes it.
editions = [
    ('book-html', 'chapters', 'Read online, a page per chapter',
     lambda p: 'starting from the table of contents'),
    ('book.html', 'book.html', 'Read online, the whole book in one page',
     size),
    ('book.pdf', 'book.pdf', 'PDF, in color',
     lambda p: f'{pages(p)} pages of 7×10 inches, {size(p)}, with the cover as its '
               'first page; for reading on a screen'),
    # The two files that a printer needs, together.
    ('book-gray.pdf', 'book-gray.pdf', 'PDF for printing the book: the interior',
     lambda p: f'{pages(p)} pages of 7×10 inches, in grayscale, {size(p)}; '
               'without the cover, which is printed apart'),
    ('print-cover.pdf', 'print-cover.pdf', 'PDF for printing the book: the cover',
     lambda p: f'back, spine and front, {size(p)}; or see a '
               '<a href="print-cover.jpg">picture of it</a>'),
    ('book-a4.pdf', 'book-a4.pdf', 'PDF for printing at home, on A4 pages',
     lambda p: f'{pages(p)} pages, {size(p)}; larger type, wider margins'),
    ('book-letter.pdf', 'book-letter.pdf',
     'PDF for printing at home, on US Letter pages',
     lambda p: f'{pages(p)} pages, {size(p)}; larger type, wider margins'),
    ('book.epub', 'book.epub', 'EPUB', lambda p: f'{size(p)}, for e-readers'),
    ('solutions.pdf', 'solutions.pdf', 'Solutions to the exercises (PDF)',
     lambda p: f'{size(p)}; a separate book'),
]

def main():
    parser = argparse.ArgumentParser(description='Make a web site of the '
                                     "book's editions.")
    parser.add_argument('--note', default='',
                        help='a sentence of HTML for the end of the page')
    parser.add_argument('--repo', help='a GitHub repository (OWNER/NAME) '
                        'that has the commit, to link to it')
    parser.add_argument('build', type=Path, help='where build-all.sh built')
    parser.add_argument('site', type=Path, help='the directory to make')
    args = parser.parse_args()

    if args.site.exists():
        shutil.rmtree(args.site)
    args.site.mkdir(parents=True)
    title = metadata('title')
    items = []
    for src, dst, name, describe in editions:
        path = args.build / src
        if not path.exists():
            continue
        if path.is_dir():
            shutil.copytree(path, args.site / dst)
        else:
            shutil.copy2(path, args.site / dst)
        href = f'{dst}/index.html' if path.is_dir() else dst
        # The e-book is always downloaded, not shown, and e-reader apps,
        # such as Kindle's, may take a book's title from its file's name:
        # save it under the book's title, rather than "book".
        download = ''
        if dst.endswith('.epub'):
            download = f' download="{escape(title)}{Path(dst).suffix}"'
        items.append(f'<li><a href="{href}"{download}>{name}</a><br>'
                     f'<span class="note">{describe(args.site / dst)}</span></li>')
    if not items:
        raise SystemExit(f'site.py: no editions in {args.build}')
    # The HTML edition's table of the chapters, which only the build reads.
    (args.site / 'chapters' / 'sitemap.json').unlink(missing_ok=True)
    cover = ''
    if (args.build / 'cover.png').exists():
        # ImageMagick 7's command is magick; version 6, as in Ubuntu 24.04,
        # has only convert.
        magick = shutil.which('magick') or 'convert'
        subprocess.run([magick, args.build / 'cover.png', '-resize', '480x',
                        args.site / 'cover.png'], check=True)
        cover = ('<img src="cover.png" alt="The cover: a shoal of small fish '
                 'swimming in the shape of a sea star">')
    if (args.site / 'print-cover.pdf').exists():
        subprocess.run(['pdftoppm', '-r', '100', '-jpeg', '-jpegopt',
                        'quality=88', '-singlefile', args.site / 'print-cover.pdf',
                        args.site / 'print-cover'], check=True)
    # GitHub Pages serves the files as they are, without Jekyll.
    (args.site / '.nojekyll').touch()

    commit = subprocess.run(['git', '-C', book, 'rev-parse', '--short=9', 'HEAD'],
                            capture_output=True, text=True).stdout.strip()
    built = f'<code>{commit}</code>'
    if args.repo and commit:
        built = (f'<a href="https://github.com/{args.repo}/commit/{commit}">'
                 f'{built}</a>')
    title = escape(title)
    subtitle = escape(metadata('subtitle'))
    status = (f'This edition was built on {date.today().strftime("%B %-d, %Y")}'
              + (f', from commit {built}' if commit else '') + '.')
    note = f'\n{args.note}' if args.note else ''
    nl = '\n'
    (args.site / 'index.html').write_text(f'''<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title}</title>
<link rel="stylesheet" href="chapters/book.css">
<style>
header {{ text-align: center; margin-bottom: 1rem; }}
h1.title {{ border: none; margin-bottom: 0.2em; }}
.subtitle {{ font-size: 1.3rem; color: var(--muted); margin: 0; }}
ul.editions {{ list-style: none; padding: 0; }}
ul.editions li {{ margin: 0 0 1em; }}
ul.editions a {{ font-size: 1.2rem; }}
.note {{ color: var(--muted); font-size: 0.95rem; }}
.cover-row {{ display: flex; gap: 2rem; align-items: flex-start; }}
.cover-row img {{ width: 240px; flex: none; box-shadow: 0 4px 14px rgba(0,0,0,0.3); }}
@media (max-width: 600px) {{
  .cover-row {{ flex-direction: column; align-items: center; }}
}}
.status {{ color: var(--muted); font-size: 0.95rem; border-top: 1px solid var(--rule);
  padding-top: 1em; margin-top: 2.5em; }}
</style>
</head>
<body>
<header>
<h1 class="title">{title}</h1>
{f'<p class="subtitle">{subtitle}</p>' if subtitle else ''}
</header>
<div class="cover-row">
{cover}
<div>
<p>A book about <a href="https://seastar.io/">Seastar</a>, the open-source
C++ framework for high-performance server applications. It is available
in these editions:</p>
<ul class="editions">
{nl.join(items)}
</ul>
</div>
</div>
<p class="status">{status}{note}</p>
</body>
</html>
''')

if __name__ == '__main__':
    main()
