#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Resumo de uma rodada do vstest pelo relatorio .trx (achado A2): o CppUnitTest do Visual Studio
#  nao tem "pulado", entao um caso que chamou T_SKIP aparece como Aprovado, so com a linha
#  "PULADO: motivo" na saida dele. Aqui o pulado sai separado do aprovado, com o motivo.
#
#  uso: python summary_vstest.py <arquivo.trx>   (saida 0 se nada falhou)

import sys
import xml.etree.ElementTree as ET
from collections import Counter

NS = "{http://microsoft.com/schemas/VisualStudio/TeamTest/2010}"


def main():
    if len(sys.argv) != 2:
        print("usage: python summary_vstest.py <file.trx>")
        return 2
    root = ET.parse(sys.argv[1]).getroot()
    passed_count, failures, skipped_ones = [], [], []
    for r in root.iter(NS + "UnitTestResult"):
        name, result_ = r.get("testName"), r.get("outcome")
        output = r.find(NS + "Output/" + NS + "StdOut")
        text_ = output.text if output is not None and output.text else ""
        reason = next((l.split("SKIPPED:", 1)[1].strip() for l in text_.splitlines() if "SKIPPED:" in l), None)
        if result_ != "Passed":
            failures.append(name)
        elif reason is not None:
            skipped_ones.append((name, reason))
        else:
            passed_count.append(name)
    total = len(passed_count) + len(skipped_ones) + len(failures)
    print("summary: %d cases: %d passed, %d skipped, %d failed" % (total, len(passed_count), len(skipped_ones), len(failures)))
    for reason, n in Counter(m for _, m in skipped_ones).most_common():
        print("  skipped %dx: %s" % (n, reason))
        print("    " + ", ".join(name for name, m in skipped_ones if m == reason))
    for name in failures:
        print("  failed: " + name)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
