#!/usr/bin/python3 -I
# Build the book (or any Pandoc Markdown file) into PDF, HTML (a single page,
# or a page for each chapter), EPUB, AZW3, GitHub Markdown and plain text.
#
# Usage: build.py [--formats pdf,html,html-chapters,epub,azw3,cover,print-cover,md,txt]
#                 [--paper 7x10|a4|letter]
#                 [--gray] [--one-pass] OUTDIR [INPUT.md...]
#
# Without INPUT files, builds the book itself, into OUTDIR/book.*: the chapters
# listed in metadata.yaml, in that order, with the parts and the switches
# between front matter, main matter, appendices and back matter between them,
# run through tools/bookfilter.py (which numbers references by label).
#
# The PDF uses LuaLaTeX with KOMA-Script's scrbook class and style/book.tex.
# Fonts are Libertinus Serif and Source Code Pro when installed (Fedora:
# texlive-libertinus-fonts, texlive-sourcecodepro); otherwise LaTeX's default
# Latin Modern is used.

import argparse
import base64
import datetime
import json
import os
import re
import shutil
import string
import subprocess
import sys
import xml.sax.saxutils
import zipfile
from pathlib import Path

import yaml

book = Path(__file__).resolve().parent.parent
style = book / 'style'
# Run with python3 -I, which leaves this directory out of the module path.
sys.path.insert(0, str(book / 'tools'))
import shoal_versions  # noqa: E402

def have_tex_file(filename):
    return subprocess.run(['kpsewhich', filename], capture_output=True).returncode == 0

def pandoc(inputs, *args, reader='markdown+pandoc_title_block'):
    cmd = ['pandoc', '-f', reader, *map(str, inputs), *args, *book_args]
    subprocess.run(cmd, check=True)

def roman(n):
    return ['I', 'II', 'III', 'IV', 'V', 'VI', 'VII', 'VIII', 'IX', 'X'][n - 1]

def book_inputs(gen):
    """Lay out the book from metadata.yaml: returns the input files, in order,
    and writes the part and marker files and the labels file into gen."""
    structure = yaml.safe_load((book / 'metadata.yaml').read_text().split('---')[1])['book']
    gen.mkdir(parents=True, exist_ok=True)
    labels, inputs = {}, [book / 'metadata.yaml']

    def chapter(name, label=None):
        path = book / 'chapters' / f'{name}.md'
        if not path.exists():
            sys.exit(f'build.py: {path} is listed in metadata.yaml but does not exist')
        text = path.read_text()
        first = text.split('\n', 1)[0]
        if label and not re.match(r'^# .*\{#' + re.escape(label) + r'[ }]', first):
            sys.exit(f'build.py: {path} must start with a heading labeled {{#{label}}}')
        # Figures are numbered within their chapter or appendix, in order,
        # as LaTeX numbers them: "Figure 5.2", "Figure A.1".
        if label:
            for i, fig in enumerate(re.findall(r'\{#(fig:[\w-]+)', text), 1):
                labels[fig] = {'kind': 'figure', 'number': f'{labels[label]["number"]}.{i}'}
        inputs.append(path)

    def marker(name):
        path = gen / f'{name}.md'
        path.write_text(f'::: {{.{name}}}\n:::\n')
        inputs.append(path)

    for name in structure.get('front', []):
        chapter(name)
    marker('mainmatter')
    number = 0
    for i, part in enumerate(structure['parts'], 1):
        label = f'part:{part["id"]}'
        labels[label] = {'kind': 'part', 'number': roman(i), 'title': part['title']}
        path = gen / f'part-{part["id"]}.md'
        path.write_text(f'::: {{.part #{label}}}\n# {part["title"]}\n\n{part.get("intro", "")}\n:::\n')
        inputs.append(path)
        for name in part['chapters']:
            number += 1
            labels[f'ch:{name}'] = {'kind': 'chapter', 'number': str(number)}
            chapter(name, f'ch:{name}')
    if structure.get('appendices'):
        marker('appendices')
        for i, name in enumerate(structure['appendices']):
            labels[f'app:{name}'] = {'kind': 'appendix', 'number': chr(ord('A') + i)}
            chapter(name, f'app:{name}')
    marker('backmatter')
    for name in structure.get('back', []):
        chapter(name)
    labels_file = gen / 'labels.json'
    labels_file.write_text(json.dumps(labels, indent=1))
    return inputs, labels_file

def solutions_title(gen):
    """The LaTeX header that adds "solutions book" to the title page."""
    path = gen / 'solutions-title.tex'
    path.write_text('\\newcommand{\\titlepageextra}{solutions book}\n')
    return path

def exercises(chapter_text):
    """The exercises of a chapter, from its "## Exercises" section: a dict
    from each exercise's number to its Markdown text, not indented."""
    m = re.search(r'^## Exercises[^\n]*\n(.*?)(?=^#|\Z)', chapter_text, re.M | re.S)
    if not m:
        return {}
    items = re.split(r'^(\d+)\. ', m.group(1), flags=re.M)
    return {int(n): '\n'.join(line[3:] if line.startswith('   ') else line
                              for line in text.rstrip().split('\n'))
            for n, text in zip(items[1::2], items[2::2])}

def with_questions(solution, chapter_text, name):
    """A solution chapter with each exercise's question, from the book's
    chapter, inserted after its "## Exercise N" heading, as a sidebar."""
    questions = exercises(chapter_text)
    out = []
    for line in solution.split('\n'):
        out.append(line)
        m = re.match(r'^## Exercise (\d+)\s*$', line)
        if m:
            n = int(m.group(1))
            if n not in questions:
                sys.exit(f'build.py: solutions/{name}.md solves exercise {n}, '
                         f'which chapters/{name}.md does not have')
            text = questions[n].split('\n')
            out += ['', '> **The exercise.** ' + text[0]] + \
                   [('> ' + l) if l else '>' for l in text[1:]]
    return '\n'.join(out)

def solutions_inputs(gen):
    """The book of solutions (--solutions): solutions/NAME.md for each of the
    book's chapters or appendices that has one, in the book's order. Returns
    the input files and a labels file with all of the book's labels, so that
    references to the book's chapters, parts and figures work, and one for
    each solution chapter, "sol:NAME", with its chapter's number, which the
    filter gives the solution chapter too."""
    _, book_labels = book_inputs(gen)
    labels = json.loads(book_labels.read_text())
    structure = yaml.safe_load((book / 'metadata.yaml').read_text().split('---')[1])['book']
    # book_inputs() wrote the marker that starts the main matter, where
    # chapters are numbered.
    inputs = [book / 'solutions' / 'metadata.yaml', gen / 'mainmatter.md']
    names = [name for part in structure['parts'] for name in part['chapters']]
    names += structure.get('appendices', [])
    for name in names:
        path = book / 'solutions' / f'{name}.md'
        if not path.exists():
            continue
        label = f'sol:{name}'
        text = path.read_text()
        if not re.match(r'^# .*\{#' + re.escape(label) + r'[ }]', text.split('\n', 1)[0]):
            sys.exit(f'build.py: {path} must start with a heading labeled {{#{label}}}')
        book_label = f'ch:{name}' if f'ch:{name}' in labels else f'app:{name}'
        labels[label] = {'kind': 'solutions', 'of': book_label,
                         'number': labels[book_label]['number']}
        for i, fig in enumerate(re.findall(r'\{#(fig:[\w-]+)', text), 1):
            labels[fig] = {'kind': 'figure', 'number': f'{labels[label]["number"]}.S{i}'}
        full = gen / 'solutions' / f'{name}.md'
        full.parent.mkdir(exist_ok=True)
        full.write_text(with_questions(text, (book / 'chapters' / f'{name}.md').read_text(), name))
        inputs.append(full)
    labels_file = gen / 'labels-solutions.json'
    labels_file.write_text(json.dumps(labels, indent=1))
    return inputs, labels_file

# Page layouts: 7x10 inches (177.8x254mm) is close to the trim size of most
# printed technical books, and is one of Amazon KDP's standard sizes, which
# booksellers other than Amazon can order too (Expanded Distribution). Its
# text area, 132x206mm, centered, is the one the book had on its first page
# size, B5 (176x250mm with 22mm margins), so that every line and page broke
# the same; centered, since geometry would otherwise make the inner and top
# margins narrower than the outer and bottom ones. A4 and US Letter are for printing at home, with a larger font
# and wide margins to keep lines at a readable length.
layouts = {
    '7x10': ['-V', 'geometry=paperwidth=7in', '-V', 'geometry=paperheight=10in',
             '-V', 'fontsize=10pt', '-V', 'geometry=textwidth=132mm',
             '-V', 'geometry=textheight=206mm', '-V', 'geometry=centering'],
    'a4': ['-V', 'papersize=a4', '-V', 'fontsize=11pt', '-V', 'geometry=margin=30mm',
           '-H', str(style / 'home-print.tex')],
    'letter': ['-V', 'papersize=letter', '-V', 'fontsize=11pt', '-V', 'geometry=margin=30mm',
               '-H', str(style / 'home-print.tex')],
}

# Code highlighting themes. 'color' is a restrained traditional scheme: bold
# navy keywords, italic green comments, dark red strings, everything else
# black. 'gray' is for print: bold keywords, italic gray comments.
token_types = ['Alert', 'Annotation', 'Attribute', 'BaseN', 'BuiltIn', 'Char', 'Comment',
               'CommentVar', 'Constant', 'ControlFlow', 'DataType', 'DecVal', 'Documentation',
               'Error', 'Extension', 'Float', 'Function', 'Import', 'Information', 'Keyword',
               'Operator', 'Other', 'Preprocessor', 'RegionMarker', 'SpecialChar',
               'SpecialString', 'String', 'Variable', 'VerbatimString', 'Warning']
keyword_types = ['Keyword', 'ControlFlow', 'DataType']
comment_types = ['Comment', 'CommentVar', 'Documentation', 'Annotation', 'Information', 'Warning']
string_types = ['String', 'Char', 'SpecialChar', 'SpecialString', 'VerbatimString']
themes = {
    'color': {**{k: ('#1a3c8c', True, False) for k in keyword_types},
              **{k: ('#3f7f5f', False, True) for k in comment_types},
              **{k: ('#a31515', False, False) for k in string_types},
              'Preprocessor': ('#1a3c8c', False, False), 'Import': ('#1a3c8c', False, False)},
    'gray': {**{k: (None, True, False) for k in keyword_types},
             **{k: ('#606060', False, True) for k in comment_types}},
}

def theme_file(outdir, name):
    styles = {k: {'text-color': None, 'background-color': None,
                  'bold': False, 'italic': False, 'underline': False} for k in token_types}
    for k, (color, bold, italic) in themes[name].items():
        styles[k].update({'text-color': color, 'bold': bold, 'italic': italic})
    path = outdir / f'{name}.theme'
    path.write_text(json.dumps({'text-color': None, 'background-color': '#f2f2f2',
                                'line-number-color': '#aaaaaa',
                                'line-number-background-color': None,
                                'text-styles': styles}, indent=1))
    return path

# The square of art/cover.svg's frame that the HTML title page shows: the
# shoal in the shape of a sea star (centered at 880,1500, with points 640
# from its center), with some sea around it.
TITLE_ART_VIEW = (130, 690, 1500, 1500)

def title_art(outdir):
    """The title page's picture: for the PDF, whose first page is already
    the cover, the black-and-white sea star (art/seastar.svg), as PDF
    (rsvg-convert, Fedora: librsvg2-tools); for the HTML, the cover's
    colorful shoal (art/cover.svg), cut to a square around the sea star, as
    outdir/cover-art.svg."""
    svg = outdir / 'gen' / 'seastar.svg'
    shutil.copy(book / 'art' / 'seastar.svg', svg)
    pdf = outdir / 'gen' / 'seastar.pdf'
    subprocess.run(['rsvg-convert', '-f', 'pdf', '-o', pdf, svg], check=True)
    x, y, w, h = TITLE_ART_VIEW
    (outdir / 'cover-art.svg').write_text(svg_document(w, h, '', f'{x} {y} {w} {h}',
                                                       cover_art()))
    tex = outdir / 'gen' / 'titleart.tex'
    tex.write_text('\\usepackage{graphicx}\n'
                   f'\\newcommand{{\\titleart}}{{\\includegraphics[width=0.5\\linewidth]{{{pdf.resolve()}}}}}\n')
    html = outdir / 'gen' / 'titleart.html'
    html.write_text('<p class="title-art"><img src="cover-art.svg" '
                    'alt="A shoal of fish in the shape of a sea star"></p>\n')
    return tex, html

def copyright_page(outdir):
    """The copyright notice, style/copyright.md, the same in every edition:
    as LaTeX, for the PDF's copyright page (\\copyrighttext, which
    style/titlepage.tex uses), as HTML, for the HTML editions, below the
    title, and as metadata ("rights"), which Pandoc puts on the EPUB's title
    page."""
    src = style / 'copyright.md'
    def convert(to):
        return subprocess.run(['pandoc', '-f', 'markdown', '-t', to, src], check=True,
                              capture_output=True, text=True).stdout
    tex = outdir / 'gen' / 'copyright.tex'
    tex.write_text('\\newcommand{\\copyrighttext}{%\n' + convert('latex') + '}\n')
    html = '<section class="copyright">\n' + convert('html') + '</section>\n'
    rights = outdir / 'gen' / 'copyright.yaml'
    rights.write_text(yaml.safe_dump({'rights': src.read_text()}, allow_unicode=True))
    return tex, html, rights

def figures(outdir, gray=False):
    """Typesets the book's figures, figures/NAME.tex (TikZ pictures, in the
    style of figures/style.tex), each in a document of its own, with the
    book's fonts: into outdir/gen/figures/NAME.pdf for LaTeX, where
    tools/bookfilter.py looks for it, and from that, with pdftocairo
    (poppler-utils), into outdir/figures/NAME.svg for the HTML editions,
    and outdir/figures/NAME.png for the EPUB (see epub_figure_image() in
    bookfilter.py). A figure is typeset again only when it, or the style,
    changed."""
    src = book / 'figures'
    if not src.is_dir():
        return
    # The grayscale edition (--gray) gets figures of its own, in gray, as
    # xcolor converts the colors, like the rest of that edition; only the
    # PDFs, since the HTML editions use the SVGs of the color ones.
    work = outdir / 'gen' / ('figures-gray' if gray else 'figures')
    work.mkdir(parents=True, exist_ok=True)
    (outdir / 'figures').mkdir(parents=True, exist_ok=True)
    style_file = src / 'style.tex'
    # The grayscale edition's changes to the style.
    gray_style = src / 'style-gray.tex'
    fonts = ''
    if have_tex_file('LibertinusSerif-Regular.otf'):
        fonts += '\\setmainfont{Libertinus Serif}\n\\setsansfont{Libertinus Sans}\n'
    if have_tex_file('SourceCodePro-Regular.otf'):
        fonts += '\\setmonofont{Source Code Pro}[Scale=MatchLowercase]\n'
    for fig in sorted(src.glob('*.tex')):
        if fig in (style_file, gray_style):
            continue
        pdf = work / f'{fig.stem}.pdf'
        svg = outdir / 'figures' / f'{fig.stem}.svg'
        newest = max(fig.stat().st_mtime, style_file.stat().st_mtime,
                     gray_style.stat().st_mtime if gray else 0)
        if pdf.exists() and (gray or svg.exists()) and pdf.stat().st_mtime >= newest:
            if not gray:
                figure_png(pdf, outdir)
            continue
        doc = work / f'{fig.stem}.doc.tex'
        doc.write_text('\\documentclass{article}\n'
                       '\\usepackage{tikz}\n'
                       '\\usepackage[active,tightpage]{preview}\n'
                       '\\PreviewEnvironment{tikzpicture}\n'
                       '\\setlength\\PreviewBorder{1pt}\n'
                       '\\usepackage{fontspec}\n' + fonts +
                       f'\\input{{{style_file.resolve()}}}\n'
                       + (f'\\selectcolormodel{{gray}}\n\\input{{{gray_style.resolve()}}}\n'
                          if gray else '') +
                       '\\begin{document}\n'
                       f'\\input{{{fig.resolve()}}}\n'
                       '\\end{document}\n')
        r = subprocess.run(['lualatex', '-interaction=nonstopmode', '-halt-on-error',
                            f'-jobname={fig.stem}', doc.name],
                           cwd=work, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode != 0:
            lines = (work / f'{fig.stem}.log').read_text(errors='replace').splitlines()
            errors = [i for i, l in enumerate(lines) if l.startswith('!')]
            first = errors[0] if errors else max(0, len(lines) - 20)
            sys.exit(f'build.py: figure {fig.name} failed:\n' + '\n'.join(lines[first:first + 12]))
        if not gray:
            subprocess.run(['pdftocairo', '-svg', str(pdf), str(svg)], check=True)
            figure_png(pdf, outdir)
    # Ready-made pictures, such as flame graphs, come as figures/NAME.svg:
    # copied for the HTML editions, and converted to PDF for LaTeX with
    # rsvg-convert (librsvg), and for the gray edition to gray with
    # Ghostscript.
    for fig in sorted(src.glob('*.svg')):
        pdf = work / f'{fig.stem}.pdf'
        svg = outdir / 'figures' / fig.name
        if pdf.exists() and (gray or svg.exists()) and pdf.stat().st_mtime >= fig.stat().st_mtime:
            continue
        if gray:
            color = work / f'{fig.stem}.color.pdf'
            subprocess.run(['rsvg-convert', '-f', 'pdf', '-o', str(color), str(fig)], check=True)
            subprocess.run(['gs', '-q', '-o', str(pdf), '-sDEVICE=pdfwrite',
                            '-sColorConversionStrategy=Gray',
                            '-dProcessColorModel=/DeviceGray', str(color)], check=True)
        else:
            shutil.copy(fig, svg)
            subprocess.run(['rsvg-convert', '-f', 'pdf', '-o', str(pdf), str(fig)], check=True)
    # The PNGs of the ready-made pictures, from their PDFs.
    if not gray:
        for fig in sorted(src.glob('*.svg')):
            figure_png(work / f'{fig.stem}.pdf', outdir)

def figure_png(pdf, outdir):
    """The EPUB's picture of a figure, outdir/figures/NAME.png, drawn from
    its PDF, 1,400 pixels wide: sharp on a phone's screen, and on a large
    tablet's. Made again only when the PDF changed."""
    png = outdir / 'figures' / f'{pdf.stem}.png'
    if png.exists() and png.stat().st_mtime >= pdf.stat().st_mtime:
        return
    subprocess.run(['pdftocairo', '-png', '-singlefile', '-scale-to-x', '1400',
                    '-scale-to-y', '-1', str(pdf), str(png.with_suffix(''))], check=True)

def cover_page(out, paper):
    """The cover, as the first page of the PDF (but not of the grayscale
    edition, which is for printing, where the cover is printed apart)."""
    cover = render_cover(out.parent / 'gen' / f'{out.stem}-cover.pdf', *paper_sizes[paper], 'mm')
    tex = out.parent / 'gen' / f'{out.stem}-cover.tex'
    tex.write_text('\\usepackage{pdfpages}\n'
                   f'\\newcommand{{\\coverpage}}{{\\includepdf{{{cover.resolve()}}}}}\n')
    return tex

def build_pdf(inputs, out, paper='7x10', gray=False, titlepage=False):
    fonts = []
    if have_tex_file('LibertinusSerif-Regular.otf'):
        fonts += ['-V', 'mainfont=Libertinus Serif']
        # Math, such as chapter 15's formula, in the matching font.
        if have_tex_file('LibertinusMath-Regular.otf'):
            fonts += ['-V', 'mathfont=Libertinus Math']
    else:
        print('note: Libertinus Serif not installed, using Latin Modern', file=sys.stderr)
    if have_tex_file('SourceCodePro-Regular.otf'):
        fonts += ['-V', 'monofont=Source Code Pro', '-V', 'monofontoptions=Scale=MatchLowercase']
    # With a document language set, Pandoc's LaTeX template loads selnolig
    # (Fedora: texlive-selnolig), which suppresses wrong ligatures.
    if not have_tex_file('selnolig.sty'):
        print('note: selnolig.sty not installed, building without a document language',
              file=sys.stderr)
        fonts += ['-M', 'lang=']
    # Number chapters ("Chapter 4"), but not the sections inside them.
    # Pandoc writes the LaTeX, and latex_to_pdf() runs LaTeX, because Pandoc
    # can't run makeindex between LaTeX runs.
    tex = out.parent / 'gen' / f'{out.stem}.tex'
    pandoc(inputs, '-s', '-o', tex, '--toc', '--toc-depth=2', '--top-level-division=chapter',
           '--number-sections', '-V', 'secnumdepth=0',
           '--highlight-style', theme_file(out.parent, 'gray' if gray else 'color'),
           '-H', style / 'book.tex', *(['-H', style / 'gray.tex'] if gray else []),
           *(['-H', art_tex, '-H', copyright_tex, '-H', style / 'titlepage.tex',
               '-H', style / 'structure.tex']
             if titlepage else []),
           *(['-H', cover_page(out, paper)] if titlepage and not gray and not args.solutions
             else []),
           *(['-H', solutions_title(out.parent / 'gen')] if args.solutions else []),
           '-V', 'documentclass=scrbook', '-V', 'classoption=open=any,numbers=noenddot,index=totoc',
           *layouts[paper], '-V', 'colorlinks=true',
           *[arg for kind in ('link', 'url', 'file', 'cite')
             for arg in ('-V', f"{kind}color={'black' if gray else '[rgb]{0.1,0.35,0.6}'}")],
           *fonts)
    latex = breakable_code(tex.read_text())
    # Pandoc's template loads babel with bidi=basic, for right-to-left
    # scripts, which the book doesn't have. Without it, the PDF is the same,
    # and every LaTeX run is about 2.5 seconds faster.
    latex = latex.replace('\\usepackage[bidi=basic,', '\\usepackage[')
    tex.write_text(latex)
    latex_to_pdf(tex, out)

def normalize_index_code(idx):
    """An \\index inside another command's argument, such as a list item's
    label or a box, is written to the .idx file with \\indexcode expanded,
    as {\\indexcodefont NAME}, where elsewhere it stays \\indexcode{NAME};
    makeindex would list the two as separate entries. Writes both the same
    way. The expansion also writes a line-break hint, \\allowbreak{}, with
    two spaces before its braces, which the name may contain."""
    text = idx.read_text()
    fixed = re.sub(r'\{\\indexcodefont ((?:[^{}]|\{\})*)\}',
                   lambda m: '\\indexcode{' + re.sub(r'\\allowbreak\s*\{\}', r'\\allowbreak{}', m[1]) + '}',
                   text)
    if fixed != text:
        idx.write_text(fixed)

def drop_pages_also_main(idx):
    """Drops from the index file the plain mentions of an entry on a page
    where the entry also has its main mention, in bold: makeindex would
    list that page twice, once in bold and once not, since their formats
    differ. A plain mention is a page (format hyperpage, with hyperref), or
    a range, of a section about the entry, that begins and ends on that
    page (|( and |), which makeindex shows as a plain page; a bold one's
    format is hyperxindexformat{\\textbf}."""
    entry = re.compile(r'^\\indexentry\{(.*)\|([()]?)'
                       r'(hyperpage|hyperxindexformat\{\\textbf\})\}\{(\d+)\}$')
    lines = idx.read_text().splitlines()
    matches = [entry.match(line) for line in lines]
    main = {(m[1], m[4]) for m in matches if m and m[3] != 'hyperpage'}
    drop = set()
    opened = {}         # each entry's ranges that are open: (line, page)
    for i, m in enumerate(matches):
        if not m or (m[1], m[4]) not in main:
            if m and m[2] == '(':
                opened.setdefault(m[1], []).append((i, m[4]))
            elif m and m[2] == ')' and opened.get(m[1]):
                opened[m[1]].pop()
            continue
        if m[2] == '' and m[3] == 'hyperpage':
            drop.add(i)
        elif m[2] == '(':
            opened.setdefault(m[1], []).append((i, m[4]))
        elif m[2] == ')' and opened.get(m[1]):
            start, page = opened[m[1]].pop()
            if page == m[4]:
                drop.update((start, i))
    idx.write_text(''.join(line + '\n' for i, line in enumerate(lines)
                           if i not in drop))

def breakable_code(latex):
    """Lets a line break inside inline code after each "::" and each "/",
    so that a long name, such as coroutine::parallel_for_each, or a path
    doesn't stick out into the margin at the end of a line. Code blocks are
    left alone, and so is the code in index entries (after "@"), which
    bookfilter.py makes breakable in its own way."""
    out = []
    i = 0
    while (j := latex.find('\\texttt{', i)) >= 0:
        k = j + len('\\texttt{')
        depth = 1
        while depth:
            if latex[k] == '\\':
                k += 2
                continue
            depth += {'{': 1, '}': -1}.get(latex[k], 0)
            k += 1
        out.append(latex[i:j])
        code = latex[j:k]
        if latex[j - 1:j] != '@':
            code = re.sub(r'::(?!\\allowbreak)', r'::\\allowbreak{}', code)
            code = re.sub(r'(?<!\\)/(?!\\allowbreak)', r'/\\allowbreak{}', code)
        out.append(code)
        i = k
    out.append(latex[i:])
    return ''.join(out)

def latex_to_pdf(tex, out):
    """Runs LuaLaTeX on tex until its cross-references settle, with
    makeindex after the first run if the document has an index, and
    copies the PDF to out."""
    work = tex.parent / f'latex-{tex.stem}'
    work.mkdir(parents=True, exist_ok=True)
    cmd = ['lualatex', '-interaction=nonstopmode', '-halt-on-error',
           f'-output-directory={work}', str(tex)]
    log = work / f'{tex.stem}.log'
    def latex():
        r = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode != 0:
            lines = log.read_text(errors='replace').splitlines()
            errors = [i for i, l in enumerate(lines) if l.startswith('!')]
            first = errors[0] if errors else max(0, len(lines) - 20)
            sys.exit('build.py: LaTeX failed:\n' + '\n'.join(lines[first:first + 20]))
    idx = work / f'{tex.stem}.idx'
    def make_index():
        if idx.exists() and idx.stat().st_size:
            normalize_index_code(idx)
            drop_pages_also_main(idx)
            # Run makeindex in the work directory: TeX Live's makeindex refuses
            # to write files given by an absolute path (openout_any = p).
            subprocess.run(['makeindex', '-q', '-s', str(style / 'book.ist'), idx.name],
                           check=True, cwd=work)
    # --one-pass: a single LaTeX run, which takes the page numbers of the
    # contents, the index and the cross-references from the previous build,
    # so they may be off where the text moved since. For previews only.
    if args.one_pass and (work / f'{tex.stem}.aux').exists():
        latex()
        make_index()
        shutil.copy(work / f'{tex.stem}.pdf', out)
        return
    # The first run reads the index that makeindex wrote last time. Start
    # without it, so that an index broken by an earlier build can't break
    # this one.
    (work / f'{tex.stem}.ind').unlink(missing_ok=True)
    latex()
    make_index()
    # Run LaTeX again until nothing changes. LaTeX warns when labels change,
    # but not when the contents do: the first run, without an index, writes
    # contents without the index's entry, which the second run prints.
    def state():
        return [f.read_bytes() if f.exists() else None
                for f in (work / f'{tex.stem}.toc', work / f'{tex.stem}.ind')]
    for _ in range(4):
        before = state()
        latex()
        make_index()
        if before == state() and not re.search(
                r'Rerun to get|Label\(s\) may have changed|Rerun LaTeX',
                log.read_text(errors='replace')):
            break
    shutil.copy(work / f'{tex.stem}.pdf', out)

def build_html(inputs, out):
    """The HTML edition as a single page, self-contained: its style sheet,
    figures and title art are embedded in it, so that the one file can be
    downloaded and read on its own."""
    shutil.copy(style / 'book.css', out.parent / 'book.css')
    pandoc(inputs, '-o', out, '-s', '--embed-resources', '--toc', '--toc-depth=2',
           '--css', 'book.css', '--number-sections', '--mathml',
           '--highlight-style', theme_file(out.parent, 'color'))
    if building_book:
        # Put the sea star below the title. (Pandoc's --include-before-body
        # would put it above the title block.) The copyright notice follows,
        # as on the back of a printed title page.
        svg = base64.b64encode((out.parent / 'cover-art.svg').read_bytes()).decode()
        art = art_html.read_text().replace('src="cover-art.svg"',
                                           f'src="data:image/svg+xml;base64,{svg}"')
        page = out.read_text()
        out.write_text(page.replace('</header>', '</header>\n' + art + copyright_html, 1))

def build_html_chapters(inputs, out):
    """The HTML edition as a directory of pages, one for each part and
    chapter, with links between them (style/chapters.html); out/index.html
    is the title page, with the table of contents."""
    shutil.rmtree(out, ignore_errors=True)
    pandoc(inputs, '-o', out, '-t', 'chunkedhtml', '--split-level=1', '--chunk-template=%i.html',
           '--template', style / 'chapters.html', '--toc', '--toc-depth=2',
           '--css', 'book.css', '--number-sections', '--mathml',
           '--highlight-style', theme_file(out.parent, 'color'))
    shutil.copy(style / 'book.css', out / 'book.css')
    if (out.parent / 'figures').is_dir():
        # The SVGs; the PNGs next to them are the EPUB's (see figure_png()).
        shutil.copytree(out.parent / 'figures', out / 'figures', dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns('*.png'))
    # Name each page as the book does ("Chapter 4: Coroutines"), in its
    # <title> and in the links to it from the neighboring pages.
    sitemap = json.loads((out / 'sitemap.json').read_text())
    book_title = sitemap['section']['title']
    labels = json.loads(Path(os.environ['BOOK_LABELS']).read_text()) if building_book else {}
    names = {}
    for entry in sitemap['subsections']:
        page = entry['section']['path'].split('#')[0]
        label = entry['section']['id'].replace('-', ':', 1)
        info = labels.get(label, {})
        if info.get('kind') == 'chapter':
            names[page] = f'Chapter {info["number"]}: {entry["section"]["title"]}'
        elif info.get('kind') == 'part':
            names[page] = f'Part {info["number"]}: {info["title"]}'
        else:
            names[page] = entry['section']['title']
    nav_link = re.compile(r'(<span class="pagenav-(?:prev|next)"><a href="([^"#]*)[^"]*"[^>]*>)(.*?)(</a>)')
    for page in out.glob('*.html'):
        html = page.read_text()
        html = nav_link.sub(lambda m: m[1] + names.get(m[2], m[3]) + m[4], html)
        if page.name == 'index.html':
            title = book_title or 'Contents'
        else:
            title = f'{names[page.name]} – {book_title}' if book_title else names[page.name]
        html = re.sub(r'<title>.*?</title>', lambda m: f'<title>{title}</title>', html, count=1,
                      flags=re.S)
        if page.name == 'index.html' and building_book:
            html = html.replace('</header>', '</header>\n' + art_html.read_text()
                                + copyright_html, 1)
        page.write_text(html)
    if building_book:
        shutil.copy(args.outdir / 'cover-art.svg', out / 'cover-art.svg')

def build_md(inputs, out):
    """The whole book as a single Markdown file, in GitHub's flavor of
    Markdown, with the code of the examples in it. Pandoc names the sections
    as GitHub does (gfm_auto_identifiers), so that the table of contents
    links to them; chapters get anchors of their own (tools/bookfilter.py)."""
    pandoc(inputs, '-o', out, '-t', 'gfm', '-s', '--template', style / 'book.gfm',
           '--toc', '--toc-depth=2', '--wrap=none',
           reader='markdown+pandoc_title_block+gfm_auto_identifiers')

def build_txt(inputs, out):
    pandoc(inputs, '-o', out, '-t', 'plain', '--columns=78', '--number-sections')

# The cover's sizes, the text of its spine and back, and the printer's
# measurements.
cover_config = yaml.safe_load((style / 'cover.yaml').read_text())
# The frame in which art/cover.svg is drawn: a B5 page, in tenths of a mm.
FRAME = (1760, 2500)

def svg_escape(s):
    return str(s).replace("'", '’').replace('&', '&amp;').replace('<', '&lt;')

def cover_art():
    """The picture of art/cover.svg, without its <svg> element."""
    art = (book / 'art' / 'cover.svg').read_text()
    return art[art.index('>', art.index('<svg')) + 1:art.rindex('</svg>')]

def front_text():
    """The front's text, the title, subtitle and author of metadata.yaml, in
    the picture's frame."""
    fw, fh = FRAME
    meta = yaml.safe_load((book / 'metadata.yaml').read_text().split('---')[1])
    def text(y, s, attrs, fill='#e8fbff', font='Libertinus Serif'):
        return (f'<text x="{fw / 2}" y="{y}" text-anchor="middle" fill="{fill}" '
                f'font-family="{font}" {attrs}>{svg_escape(s)}</text>\n')
    caps = 'font-size="62" letter-spacing="14"'
    lines = []
    # "Asynchronous Programming with Seastar": the name of Seastar large,
    # the rest above it.
    before, with_, name = meta['title'].rpartition(' with ')
    if with_:
        lines += [text(300, before.upper(), caps),
                  text(390, 'with', 'font-size="56" font-style="italic"')]
    lines.append(text(600, name, 'font-size="250"', '#ffffff', 'Libertinus Serif Display'))
    if meta.get('subtitle'):
        lines.append(text(705, meta['subtitle'].upper(), 'font-size="44" letter-spacing="12"'))
    author = meta['author']
    if author.startswith('Edited by '):
        lines.append(text(2275, 'Edited by', 'font-size="54" font-style="italic"', '#bfe6f2'))
        author = author[len('Edited by '):]
    lines.append(text(2385, author.upper(), 'font-size="70" letter-spacing="6"', '#ffffff'))
    return ''.join(lines)

def svg_document(width, height, unit, viewbox, body):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}{unit}" '
            f'height="{height}{unit}" viewBox="{viewbox}">{body}</svg>\n')

def cover_svg(width, height, unit='px'):
    """The front cover, width x height (in px or mm), as SVG. The picture's
    frame is scaled to fit the cover; the picture's water, which extends
    beyond the frame, fills the rest."""
    fw, fh = FRAME
    scale = min(width / fw, height / fh)
    vw, vh = width / scale, height / scale
    return svg_document(width, height, unit,
                        f'{(fw - vw) / 2:.2f} {(fh - vh) / 2:.2f} {vw:.2f} {vh:.2f}',
                        cover_art() + front_text())

def build_print_cover(out, pages):
    """The printed book's whole cover, as one sheet: the back, the spine,
    whose width depends on the number of pages, and the front, with bleed
    on every side, as style/cover.yaml says. rsvg-convert draws the picture
    and the text of the front and the spine, and LuaLaTeX sets the back's
    text over it."""
    p = cover_config['print']
    tw, th = p['trim']
    bleed, margin = p['bleed'], p['margin']
    spine = pages * p['page_thickness']
    width, height = 2 * tw + spine + 2 * bleed, th + 2 * bleed
    fw, fh = FRAME
    scale = min(tw / fw, th / fh)          # mm per unit of the frame
    def u(mm):
        return mm / scale
    # The frame is centered on each of the back and the front.
    ox, oy = (u(tw) - fw) / 2, u(bleed) + (u(th) - fh) / 2
    body = [f'<g transform="translate({u(bleed + tw + spine) + ox:.2f} {oy:.2f})">',
            cover_art(), front_text(), '</g>',
            f'<use href="#back" transform="translate({u(bleed) + ox:.2f} {oy:.2f})"/>']
    if pages >= p['spine_text_min_pages']:
        # The spine's text, read from top to bottom, in the front's styles,
        # all of one size: the rest of the title in spaced capitals, the
        # name of Seastar in the display font, and the author's name in
        # spaced capitals.
        cx = u(bleed + tw + spine / 2)
        size = min(58, u(spine) * 0.45)
        def spine_text(y, anchor, spans):
            # dy centers the capitals on the spine.
            return (f'<text transform="translate({cx:.2f} {y:.2f}) rotate(90)" '
                    f'dy="{0.33 * size:.1f}" text-anchor="{anchor}" fill="#ffffff" '
                    f'font-family="Libertinus Serif" font-size="{size:.1f}">{spans}</text>')
        def span(s, attrs=''):
            return f'<tspan {attrs}>{svg_escape(s)}</tspan>'
        caps = f'letter-spacing="{0.12 * size:.1f}"'
        before, with_, name = cover_config['spine']['title'].rpartition(' with ')
        # rsvg drops spaces at the edges of a <tspan>, so dx makes the gaps.
        title = (span(before.upper(), caps) +
                 span('with', f'dx="{0.2 * size:.1f}" font-style="italic"')
                 if with_ else '')
        # The display font's lowercase looks smaller than capitals of the same
        # size; a quarter larger, its capital S is as tall as theirs.
        title += span(name, f'dx="{0.3 * size:.1f}" font-size="{1.25 * size:.1f}" '
                            f'font-family="Libertinus Serif Display"')
        author = span(cover_config['spine']['author'].upper(), caps)
        body += [spine_text(u(bleed + 25), 'start', title),
                 spine_text(u(bleed + th - 25), 'end', author)]
    gen = out.parent / 'gen'
    svg = gen / f'{out.stem}-art.svg'
    svg.write_text(svg_document(width, height, 'mm', f'0 0 {u(width):.2f} {u(height):.2f}',
                                ''.join(body)))
    art = gen / f'{out.stem}-art.pdf'
    subprocess.run(['rsvg-convert', '-f', 'pdf', '-o', art, svg], check=True)
    # The back's text, from Markdown, in white over the picture.
    def latex(markdown):
        return subprocess.run(['pandoc', '-f', 'markdown', '-t', 'latex'], input=markdown,
                              check=True, capture_output=True, text=True).stdout
    back = cover_config['back']
    # The text is narrower than the space between the margins, to keep its
    # lines short enough to read easily.
    left, column = bleed + 18, tw - 36
    about_width = tw - 18 - margin - p['barcode'][0] - 8
    # An optional line at the bottom, beside the barcode.
    about = ''
    if back.get('about'):
        about = (rf'\put({left:.2f},{bleed + 14:.2f}){{\parbox[b]{{{about_width:.2f}mm}}'
                 rf'{{\raggedright\color{{white!80!cyan}}\fontsize{{9.5}}{{12.5}}\selectfont '
                 rf'{latex(back["about"])}}}}}')
    tex = gen / f'{out.stem}.tex'
    tex.write_text(string.Template(r"""\documentclass{article}
\usepackage[paperwidth=${width}mm,paperheight=${height}mm,margin=0mm]{geometry}
\usepackage{fontspec,graphicx,xcolor,eso-pic}
\setmainfont{Libertinus Serif}
\newfontfamily\display{Libertinus Serif Display}
\providecommand{\tightlist}{\setlength{\itemsep}{0pt}\setlength{\parskip}{0pt}}
\setlength{\parindent}{0pt}
\frenchspacing
\makeatletter
\def\@listI{\leftmargin\leftmargini\topsep 0pt\partopsep 0pt\parsep 0pt\itemsep 0pt}
\makeatother
\pagestyle{empty}
\begin{document}
\AddToShipoutPictureBG*{\AtPageLowerLeft{\includegraphics[width=${width}mm,height=${height}mm]{${art}}}}
\AddToShipoutPictureFG*{\AtPageLowerLeft{\color{white}\setlength{\unitlength}{1mm}%
\put(${left},${tagline_y}){\parbox[t]{${column}mm}{\raggedright\display
  \fontsize{22}{27}\selectfont ${tagline}}}%
\put(${left},${text_y}){\parbox[t]{${column}mm}{\fontsize{11.5}{15.5}\selectfont
  \setlength{\parskip}{0.7em}${text}}}%
${about}}}
\null
\end{document}
""").substitute(width=f'{width:.3f}', height=f'{height:.3f}', art=art.resolve(),
                left=f'{left:.2f}', column=f'{column:.2f}',
                tagline_y=f'{height - bleed - 28:.2f}', text_y=f'{height - bleed - 58:.2f}',
                tagline=latex(back['tagline']), text=latex(back['text']), about=about))
    latex_to_pdf(tex, out)
    return out

# The page sizes of the layouts, in mm, for the PDF's cover.
paper_sizes = {'7x10': (177.8, 254), 'a4': (210, 297), 'letter': (215.9, 279.4)}

def render_cover(out, width, height, unit='px'):
    """The front cover, width x height, as out, a .pdf or a .png, made from
    SVG by rsvg-convert."""
    src = args.outdir / 'gen' / f'{out.name}.svg'
    src.write_text(cover_svg(width, height, unit))
    subprocess.run(['rsvg-convert', '-f', out.suffix[1:], '-o', out, src], check=True)
    return out

def build_cover(outdir):
    """The book's front cover alone: cover.pdf, of the printed book's page
    size, and cover.png, for the e-books, of the size style/cover.yaml says."""
    return (render_cover(outdir / 'cover.pdf', *cover_config['print']['trim'], 'mm'),
            render_cover(outdir / 'cover.png', *cover_config['ebook']))

def epub_date(outdir):
    """Dublin Core metadata for the EPUB, which Pandoc can't make right from
    the book's own. EPUB requires an ISO date (such as 2026-11), which Pandoc
    can't make from the book's date ("November 2026"); the title page still
    shows the book's date as written. And the copyright notice, which the
    title page shows as it is, Pandoc makes into the EPUB's "rights" by
    joining its paragraphs without a space between them, so give it the
    notice as plain text, its paragraphs joined by spaces."""
    meta = yaml.safe_load((book / 'metadata.yaml').read_text().split('---')[1])
    try:
        date = datetime.datetime.strptime(str(meta.get('date')), '%B %Y').strftime('%Y-%m')
    except ValueError:
        date = datetime.date.today().isoformat()
    notice = subprocess.run(['pandoc', '-f', 'markdown', '-t', 'plain', '--wrap=none',
                             style / 'copyright.md'], check=True,
                            capture_output=True, text=True).stdout
    rights = ' '.join(p.strip() for p in notice.split('\n\n') if p.strip())
    path = outdir / 'gen' / 'epub-metadata.xml'
    path.write_text(f'<dc:date>{date}</dc:date>\n'
                    f'<dc:rights>{xml.sax.saxutils.escape(rights)}</dc:rights>\n')
    return path

def epub_metadata(outdir):
    """A copy of metadata.yaml for the EPUB, in which "author: Edited by X"
    becomes a creator X whose role is editor, so that e-book libraries list
    the book under X, not under "Edited by". (epub.css puts "Edited by" back
    on the EPUB's title page.)"""
    text = (book / 'metadata.yaml').read_text()
    text = re.sub(r'(?m)^author: Edited by (.+)$',
                  lambda m: f'creator:\n  - role: edt\n    text: "{m.group(1)}"', text)
    path = outdir / 'gen' / 'metadata-epub.yaml'
    path.write_text(text)
    return path

def build_epub(inputs, out):
    book_only = []
    if building_book:
        if not args.solutions:
            book_only = ['--epub-cover-image', build_cover(out.parent)[1]]
        book_only += ['--epub-metadata', epub_date(out.parent),
                     '--metadata-file', copyright_yaml]
        meta = epub_metadata(out.parent)
        inputs = [meta if Path(i) == book / 'metadata.yaml' else i for i in inputs]
    pandoc(inputs, '-o', out, '-t', 'epub3', '--toc', '--toc-depth=2', '--number-sections',
           '--mathml', '--css', style / 'epub.css', '--split-level=1',
           '--highlight-style', theme_file(out.parent, 'color'),
           *epub_fonts(out.parent), *book_only)
    finish_epub(out, epub_front_matter(out.parent)
                if building_book and not args.solutions else None)

def epub_front_matter(outdir):
    """The EPUB's title page and copyright page, laid out as in the PDF
    (style/titlepage.tex), for finish_epub(): Pandoc's own title page has
    only the title's text, with the copyright notice under it. Returns the
    two pages' HTML, and the black-and-white sea star (art/seastar.svg) of
    the title page as a PNG, which e-readers draw where they don't draw
    SVG."""
    meta = yaml.safe_load((book / 'metadata.yaml').read_text().split('---')[1])
    esc = xml.sax.saxutils.escape
    title, subtitle = meta['title'], meta.get('subtitle', '')
    date, author = str(meta.get('date', '')), meta.get('author', '')
    # As in the PDF: "asynchronous programming", "with", "Seastar". The three
    # lines are one heading, since e-readers start a page before a heading.
    if ' with ' in title:
        before, after = title.rsplit(' with ', 1)
        heading = (f'<h1 class="title"><span class="title-top">{esc(before.lower())}</span><br />'
                   f'<span class="title-with">with</span><br />'
                   f'<span class="title-main">{esc(after)}</span></h1>')
    else:
        heading = f'<h1 class="title"><span class="title-main">{esc(title)}</span></h1>'
    art = outdir / 'gen' / 'seastar.png'
    subprocess.run(['rsvg-convert', '-w', '900', '-o', art, book / 'art' / 'seastar.svg'],
                   check=True)
    title_page = (f'{heading}\n<hr class="title-rule" />\n'
                  '<p class="title-art"><img src="../media/seastar.png" '
                  'alt="A sea star, drawn in black and white" /></p>\n'
                  f'<p class="title-author">{esc(author)}</p>\n'
                  f'<p class="title-date">{esc(" · ".join(x for x in (subtitle, date) if x).lower())}</p>')
    notice = subprocess.run(['pandoc', '-f', 'markdown', '-t', 'html', style / 'copyright.md'],
                            check=True, capture_output=True, text=True).stdout
    copyright = (f'<p><i>{esc(title)}</i><br />{esc(", ".join(x for x in (subtitle, date) if x))}</p>\n'
                 + notice)
    return title_page, copyright, art

# The fonts of the PDF that the EPUB carries, so that e-readers show the
# book in them (unless the reader chooses another font): Libertinus Serif
# for the text, and Source Code Pro for code. Each: its file, its family,
# and its weight and style for CSS.
epub_font_faces = [
    ('LibertinusSerif-Regular.otf', 'Libertinus Serif', 'normal', 'normal'),
    ('LibertinusSerif-Italic.otf', 'Libertinus Serif', 'normal', 'italic'),
    ('LibertinusSerif-Bold.otf', 'Libertinus Serif', 'bold', 'normal'),
    ('LibertinusSerif-BoldItalic.otf', 'Libertinus Serif', 'bold', 'italic'),
    ('LibertinusSerifDisplay-Regular.otf', 'Libertinus Serif Display', 'normal', 'normal'),
    ('SourceCodePro-Regular.otf', 'Source Code Pro', 'normal', 'normal'),
    ('SourceCodePro-It.otf', 'Source Code Pro', 'normal', 'italic'),
    ('SourceCodePro-Bold.otf', 'Source Code Pro', 'bold', 'normal'),
]

def epub_fonts(outdir):
    """Pandoc's arguments that embed the fonts of epub_font_faces that are
    installed, with a stylesheet of their @font-face rules: Pandoc puts the
    fonts in the EPUB's fonts/, next to its styles/. Text whose font isn't
    installed stays in the e-reader's font."""
    args, css = [], []
    for name, family, weight, style_ in epub_font_faces:
        # TeX's fonts, or else the system's.
        found = subprocess.run(['kpsewhich', name], capture_output=True, text=True)
        path = found.stdout.strip()
        if found.returncode:
            listed = subprocess.run(['fc-list', '--format', '%{file}\\n'],
                                    capture_output=True, text=True).stdout.split()
            path = next((f for f in listed if Path(f).name == name), None)
            if not path:
                continue
        args += ['--epub-embed-font', path]
        css.append(f'@font-face {{ font-family: "{family}"; font-weight: {weight}; '
                   f'font-style: {style_}; src: url("../fonts/{name}"); }}')
    families = {family for name, family, _, _ in epub_font_faces
                if f'fonts/{name}' in ''.join(css)}
    if 'Libertinus Serif' in families:
        css.append('body { font-family: "Libertinus Serif", serif; }')
    path = outdir / 'gen' / 'epub-fonts.css'
    path.write_text('\n'.join(css) + '\n')
    return args + ['--css', path]

def finish_epub(epub, front=None):
    """Fix what Pandoc's EPUB shows badly on e-readers, Kindle's especially:

    - Pandoc marks the cover image the EPUB 3 way, with the property
      cover-image, but Amazon's Send to Kindle, and other readers, look for
      the older <meta name="cover"> too, and without it show no cover.
    - Pandoc also puts the cover image on a page of its own, the EPUB's
      first. Kindle makes a cover page of its own from the cover image, and
      shows Pandoc's page after it, the image cut over two pages; other
      readers show the cover from the metadata too. So the page is removed.
    - The table of contents that Pandoc shows, its navigation document, is
      a plain list, which e-readers show with no style. Readers use it for
      their own menus, so it stays, but out of the pages: in its place is a
      "Contents" page, contents.xhtml, laid out like the PDF's, with each
      part and chapter on a line of its own, in larger type, and each
      chapter's sections run together after it, separated by dots.
    - Pandoc's title page has only the title, and the copyright notice
      under it. With front, from epub_front_matter(), the title page is
      the PDF's, with its picture, and the notice gets a page of its own.
    - Pandoc puts the styles of the code's colors in a <style> element in
      every page, which some e-readers ignore. They go into a stylesheet,
      styles/highlighting.css, that every page links to.

    The EPUB is rewritten with its mimetype file first and uncompressed, as
    EPUB requires."""
    with zipfile.ZipFile(epub) as z:
        files = {info.filename: [info, z.read(info)] for info in z.infolist()}
    opf_name = next(n for n in files if n.endswith('.opf'))
    root = opf_name.rsplit('/', 1)[0] + '/'
    opf = files[opf_name][1].decode()
    # The cover: declared the old way too, and its page removed.
    cover = re.search(r'<item [^>]*properties="cover-image"[^>]*>', opf)
    if cover and '<meta name="cover"' not in opf:
        image = re.search(r'id="([^"]+)"', cover[0])[1]
        opf = opf.replace('</metadata>',
                          f'  <meta name="cover" content="{image}" />\n  </metadata>', 1)
        ncx = root + 'toc.ncx'
        if ncx in files:
            files[ncx][1] = re.sub(rb'<meta name="cover" content="[^"]*"',
                                   f'<meta name="cover" content="{image}"'.encode(),
                                   files[ncx][1])
    page = re.search(r'<item id="([^"]+)" href="(text/cover\.xhtml)"[^>]*/>\n?', opf)
    if page:
        opf = opf.replace(page[0], '')
        opf = re.sub(rf'\s*<itemref idref="{page[1]}"[^>]*/>', '', opf)
        opf = re.sub(r'\s*<reference type="cover"[^>]*/>', '', opf)
        del files[root + page[2]]
        nav = files[root + 'nav.xhtml']
        nav[1] = re.sub(rb'\s*<li>\s*<a href="text/cover\.xhtml"[^>]*>[^<]*</a>\s*</li>',
                        b'', nav[1])
    # The Contents page, made from the navigation document's list.
    nav = files[root + 'nav.xhtml']
    contents = epub_contents_page(nav[1].decode(), files)
    if contents:
        files[root + 'text/contents.xhtml'] = [
            zipfile.ZipInfo(root + 'text/contents.xhtml'), contents.encode()]
        opf = opf.replace('<item id="nav"', '<item id="contents_xhtml" href="text/contents.xhtml" '
                          'media-type="application/xhtml+xml" />\n    <item id="nav"', 1)
        opf = re.sub(r'<itemref idref="nav"\s*/>', '<itemref idref="contents_xhtml" />', opf)
        nav[1] = nav[1].replace(b'<a href="#toc" epub:type="toc">',
                                b'<a href="text/contents.xhtml" epub:type="toc">')
    if front:
        title_page, copyright, art = front
        page = files[root + 'text/title_page.xhtml']
        page[1] = re.sub(rb'(<section epub:type="titlepage" class="titlepage">).*?(</section>)',
                         lambda m: m[1] + b'\n' + title_page.encode() + b'\n' + m[2],
                         page[1], flags=re.S)
        files[root + 'media/seastar.png'] = [zipfile.ZipInfo(root + 'media/seastar.png'),
                                             art.read_bytes()]
        files[root + 'text/copyright.xhtml'] = [
            zipfile.ZipInfo(root + 'text/copyright.xhtml'),
            epub_page('Copyright', '<section epub:type="copyright-page" class="copyright-page">\n'
                      + copyright + '</section>', files).encode()]
        opf = opf.replace('<item id="nav"',
                          '<item id="seastar_png" href="media/seastar.png" media-type="image/png" />\n'
                          '    <item id="copyright_xhtml" href="text/copyright.xhtml" '
                          'media-type="application/xhtml+xml" />\n    <item id="nav"', 1)
        opf = re.sub(r'(<itemref idref="title_page_xhtml"[^>]*/>)',
                     r'\1\n    <itemref idref="copyright_xhtml" />', opf)
    # The code's colors, in a stylesheet of their own.
    style_re = re.compile(rb'<style>\s*/\* CSS for syntax highlighting \*/.*?</style>', re.S)
    styles = {style_re.search(data)[0] for name, (info, data) in files.items()
              if name.endswith('.xhtml') and style_re.search(data)}
    if len(styles) == 1:
        css = styles.pop()
        files[root + 'styles/highlighting.css'] = [
            zipfile.ZipInfo(root + 'styles/highlighting.css'),
            re.sub(rb'^<style>|</style>$', b'', css)]
        for name, entry in files.items():
            if name.endswith('.xhtml'):
                entry[1] = entry[1].replace(
                    css, b'<link rel="stylesheet" type="text/css" href="../styles/highlighting.css" />')
        opf = opf.replace('<item id="nav"', '<item id="highlighting_css" href="styles/highlighting.css" '
                          'media-type="text/css" />\n    <item id="nav"', 1)
    files[opf_name][1] = opf.encode()
    with zipfile.ZipFile(epub, 'w') as z:
        for name, (info, data) in sorted(files.items(), key=lambda f: f[0] != 'mimetype'):
            z.writestr(info, data, compress_type=zipfile.ZIP_STORED
                       if name == 'mimetype' else zipfile.ZIP_DEFLATED)

def epub_contents_page(nav, files):
    """The "Contents" page for the EPUB (see finish_epub), from the list in
    nav, the navigation document: each entry at its top level, a part or a
    chapter, a paragraph of its own; and the entries under a chapter, its
    sections, one paragraph, indented. Simple paragraphs, because e-readers
    support few of the ways CSS has to align text (ReadEra ignores the
    width of an inline block and a negative indent), and show a table as
    one. A chapter page's head gives the page its stylesheets. Returns None
    if nav has no list."""
    toc = re.search(r'<nav epub:type="toc".*?<ol class="toc">(.*)</ol></nav>', nav, re.S)
    if not toc:
        return None
    ns = '{http://www.w3.org/1999/xhtml}'
    import xml.etree.ElementTree as ET
    esc = xml.sax.saxutils.escape
    top = ET.fromstring(f'<ol xmlns="http://www.w3.org/1999/xhtml">{toc[1]}</ol>')
    def link(a):
        href = a.get('href').removeprefix('text/')
        number = a.find(f'{ns}span')
        title = ''.join(a.itertext())
        if number is None:
            return f'<a href="{href}">{esc(title)}</a>'
        num = ''.join(number.itertext())
        kind = 'part-number' if 'part-number' in number.get('class', '') else 'toc-number'
        return (f'<a href="{href}"><span class="{kind}">{esc(num)}</span> '
                f'{esc(title[len(num):].strip())}</a>')
    body = []
    for li in top.findall(f'{ns}li'):
        a = li.find(f'{ns}a')
        number = a.find(f'{ns}span')
        is_part = number is not None and 'part-number' in number.get('class', '')
        body.append(f'<p class="{"toc-part" if is_part else "toc-chapter"}">{link(a)}</p>')
        sections = li.find(f'{ns}ol')
        if sections is not None:
            body.append('<p class="toc-sections">' + ' · '.join(
                link(s.find(f'{ns}a')) for s in sections.findall(f'{ns}li')) + '</p>')
    nl = '\n'
    return epub_page('Contents', f'<section epub:type="toc" class="contents">\n'
                     f'<h1 class="contents-title">Contents</h1>\n{nl.join(body)}\n</section>', files)

def epub_page(title, body, files):
    """A page of front matter for the EPUB, with the given title and body,
    and the head of a chapter's page, for its stylesheets."""
    chapter = next(data.decode() for name, (info, data) in sorted(files.items())
                   if re.search(r'/text/ch\d+\.xhtml$', name))
    head = re.search(r'<head>.*?</head>', chapter, re.S)[0]
    head = re.sub(r'<title>.*?</title>', f'<title>{title}</title>', head)
    prologue = chapter[:chapter.index('<head>')]
    return (f'{prologue}{head}\n<body epub:type="frontmatter">\n{body}\n</body>\n</html>\n')

def build_azw3(epub, out):
    """The Kindle format, converted from the EPUB by Calibre's ebook-convert
    (Fedora: calibre). Kindles also accept the EPUB itself, through Amazon's
    Send to Kindle, which converts it."""
    if not shutil.which('ebook-convert'):
        sys.exit('build.py: azw3 needs ebook-convert, from Calibre (Fedora: dnf install calibre)')
    if not epub.exists():
        build_epub(args.inputs, epub)
    subprocess.run(['ebook-convert', epub, out], check=True, stdout=subprocess.DEVNULL)

parser = argparse.ArgumentParser()
parser.add_argument('--formats', default='pdf',
                    help='comma-separated, from: pdf,html,html-chapters,epub,azw3,cover,print-cover,md,txt,all '
                         '(default pdf; all means all but azw3)')
parser.add_argument('--paper', choices=layouts, default='7x10',
                    help='PDF page size (default 7x10, inches)')
parser.add_argument('--gray', action='store_true', help='grayscale PDF, for print')
parser.add_argument('--one-pass', action='store_true',
                    help='PDF: run LaTeX once, with the page numbers of the previous build, '
                         'which may be off; for quick previews, not for publishing')
parser.add_argument('--solutions', action='store_true',
                    help='the book of solutions to the exercises (solutions/), instead of the book')
parser.add_argument('outdir', type=Path)
parser.add_argument('inputs', nargs='*', type=Path)
args = parser.parse_args()
args.outdir.mkdir(parents=True, exist_ok=True)
building_book = not args.inputs
if building_book:
    # The book shows code from every version of Shoal; the earlier versions'
    # directories are made from their deltas (see tools/shoal_versions.py).
    shoal_versions.ensure()
book_args = []
if args.inputs:
    stem = args.inputs[0].stem
else:
    if args.solutions:
        args.inputs, labels_file = solutions_inputs(args.outdir / 'gen')
        os.environ['BOOK_SOLUTIONS'] = '1'
    else:
        args.inputs, labels_file = book_inputs(args.outdir / 'gen')
    os.environ['BOOK_LABELS'] = str(labels_file)
    book_args = ['--filter', str(book / 'tools' / 'bookfilter.py'),
                 '--resource-path', f'{args.outdir}:{book}']
    art_tex, art_html = title_art(args.outdir)
    copyright_tex, copyright_html, copyright_yaml = copyright_page(args.outdir)
    figures(args.outdir)
    if args.gray:
        figures(args.outdir, gray=True)
        os.environ['BOOK_GRAY'] = '1'
    stem = 'solutions' if args.solutions else 'book'
formats = args.formats.split(',')
if 'all' in formats:
    formats = ['pdf', 'html', 'html-chapters', 'epub', 'md', 'txt'] + \
              [f for f in formats if f not in ('all', 'pdf', 'html', 'html-chapters', 'epub', 'md', 'txt')]
for fmt in formats:
    if fmt == 'pdf':
        variant = ('' if args.paper == '7x10' else f'-{args.paper}') + ('-gray' if args.gray else '')
        out = args.outdir / f'{stem}{variant}.pdf'
        build_pdf(args.inputs, out, args.paper, args.gray, titlepage=building_book)
    elif fmt == 'html':
        out = args.outdir / f'{stem}.html'
        build_html(args.inputs, out)
    elif fmt == 'html-chapters':
        out = args.outdir / f'{stem}-html'
        build_html_chapters(args.inputs, out)
    elif fmt == 'md':
        out = args.outdir / f'{stem}.md'
        build_md(args.inputs, out)
    elif fmt == 'txt':
        out = args.outdir / f'{stem}.txt'
        build_txt(args.inputs, out)
    elif fmt == 'epub':
        out = args.outdir / f'{stem}.epub'
        build_epub(args.inputs, out)
    elif fmt == 'azw3':
        out = args.outdir / f'{stem}.azw3'
        build_azw3(args.outdir / f'{stem}.epub', out)
    elif fmt == 'print-cover':
        log = args.outdir / 'gen' / 'latex-book-gray' / 'book-gray.log'
        if not building_book or args.solutions:
            parser.error('print-cover: only the book has a cover')
        if not log.exists():
            parser.error('print-cover: build the grayscale PDF first (--gray), '
                         'whose page count sets the width of the spine')
        pages = int(re.search(r'Output written on\s.*?\((\d+)\s+pages',
                              log.read_text(errors='replace'), re.S)[1])
        out = build_print_cover(args.outdir / 'print-cover.pdf', pages)
    elif fmt == 'cover':
        if not building_book or args.solutions:
            parser.error('cover: only the book has a cover')
        out = ' '.join(str(p) for p in build_cover(args.outdir))
    else:
        parser.error(f'unknown format {fmt}')
    print(out)
