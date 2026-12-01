# MKW PS5 (rumbo 2026-11-16: docs/HOJA_DE_RUTA.md). El Makefile del runtime propio está en legacy/Makefile.
PYTHON ?= python3

.PHONY: guard test

guard:
	$(PYTHON) tools/repo_guard.py

# Las pruebas de port/ (mkw-recomp) se ejecutan dentro del contenedor Linux: ver docs/HOJA_DE_RUTA.md, fase 0.
test: guard
	$(PYTHON) -m unittest discover -s tests -p 'test_*.py' -v
