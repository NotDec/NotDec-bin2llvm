"""Function-level semantic-equivalence verification for lifted binaries.

Public entry point is ``scripts/native-sem-equiv-verify.py``; see
``sem_equiv/README.md`` for usage.  Submodules:

* :mod:`sem_equiv.align` -- match GT bitcode functions to lifted defines
  using the standalone ``.debug`` ELF (``.symtab`` + DWARF).
* :mod:`sem_equiv.canonicalize` -- one-step canonicalization of a
  GT/lifted pair into a single-function Alive2-ready module pair.
* :mod:`sem_equiv.verify_alive2` -- two-stage Alive2 cascade verifier.
* :mod:`sem_equiv.report` -- ``sem_equiv.json`` / ``sem_equiv.md`` writers.
"""

__all__ = ["align", "canonicalize", "verify_alive2", "report"]
__version__ = "1.0.0"
