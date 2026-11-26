XELATEX    := xelatex
PDFTOPPM   := pdftoppm
PDFTOCAIRO := pdftocairo
DPI        := 600

SRCS := $(wildcard *.tex)
PDFS := $(SRCS:.tex=.pdf)
SVGS := $(SRCS:.tex=.svg)
PNGS := $(SRCS:.tex=.png)

.PHONY: all clean distclean

all: $(PDFS) $(SVGS) $(PNGS)

%.pdf: %.tex
	$(XELATEX) -interaction=nonstopmode -halt-on-error $<

%.svg: %.pdf
	$(PDFTOCAIRO) -svg $< $@

%.png: %.pdf
	$(PDFTOPPM) -png -r $(DPI) -singlefile $< $*

clean:
	rm -f *.aux *.log *.fls *.fdb_latexmk *.xdv

distclean: clean
	rm -f *.pdf *.svg *.png
