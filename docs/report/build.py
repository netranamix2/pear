# build.py - makes report.pdf in the repo root from the six section files.
# Owner: Diyora (Operations and report).
#
#   python3 -m venv /tmp/rv && /tmp/rv/bin/pip install weasyprint markdown
#   /tmp/rv/bin/python docs/report/build.py docs/report report.pdf
#
# Four pages at most (Details 2 section 5): check with pdfinfo report.pdf.

import sys, markdown, weasyprint, os
src = sys.argv[1]; out = sys.argv[2]
parts = []
for f in ["1-design.md","2-protocol.md","3-policy.md","4-journal.md","5-failure.md","6-owners.md"]:
    parts.append(markdown.markdown(open(os.path.join(src,f)).read(), extensions=["tables","fenced_code"]))
css = """
@page { size: A4; margin: 14mm 15mm 14mm 15mm;
  @bottom-center { content: "Team 5 - pear - page " counter(page) " of " counter(pages); font-size: 7.5pt; color: #666; font-family: "DejaVu Sans", sans-serif; } }
body { font-family: 'DejaVu Sans', sans-serif; font-size: 8.6pt; line-height: 1.32; color: #111; }
h1.title { font-size: 14pt; margin: 0 0 1mm 0; }
p.sub { margin: 0 0 3mm 0; color: #444; font-size: 8.5pt; }
h2 { font-size: 9.6pt; margin: 3mm 0 1mm 0; }
h1 { font-size: 11.5pt; margin: 4mm 0 1.5mm 0; border-bottom: 1px solid #999; padding-bottom: 0.5mm; }
p, ul { margin: 1.2mm 0; } li { margin: 0.4mm 0; } ul { padding-left: 5mm; }
code { font-family: 'DejaVu Sans Mono', monospace; font-size: 7.8pt; }
pre { background: #f4f4f4; border: 1px solid #ddd; padding: 1.5mm 2mm; font-size: 7.2pt; line-height: 1.25; margin: 1.5mm 0; white-space: pre-wrap; }
pre code { font-size: 7.2pt; }
table { border-collapse: collapse; width: 100%; margin: 1.5mm 0; font-size: 7.9pt; }
th, td { border: 1px solid #bbb; padding: 0.8mm 1.5mm; text-align: left; vertical-align: top; }
th { background: #e8e8e8; }
img { width: 100%; }
"""
html = f"""<html><head><meta charset='utf-8'><style>{css}</style></head><body>
<h1 class='title'>pear: a job runner</h1>
<p class='sub'>SOC 3010 Operating Systems, Term Project. Team 5 (job ids T5-1, T5-2, ...). Team leader: Akmal.
Repository: github.com/netranamix2/pear</p>
{''.join(parts)}</body></html>"""
weasyprint.HTML(string=html, base_url=src).write_pdf(out)
