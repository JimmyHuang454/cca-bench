LATEXMK := latexmk
XELATEX := xelatex
MAIN    := main

.PHONY: all pdf clean distclean

all: pdf

pdf:
	$(LATEXMK) -xelatex -interaction=nonstopmode -halt-on-error $(MAIN).tex

once:
	$(XELATEX) -interaction=nonstopmode -halt-on-error $(MAIN).tex

clean:
	$(LATEXMK) -c $(MAIN).tex
	rm -f *.bbl *.blg *.xdv *.run.xml *.bcf

distclean: clean
	rm -f $(MAIN).pdf
