# SPDX-License-Identifier: Apache-2.0
"""Add test-only reports to the already-built host test executable.

The API-level oracle remains native/QEMU. These reports only identify decode
and translation support, not correct execution. No production source changes.
"""
import argparse
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle
import descriptors, fp_observer


def replace(path,old,new):
    s=path.read_text()
    if s.count(old)!=1:
        raise ValueError(f"pinned test receipt hook changed: {path.name}")
    path.write_text(s.replace(old,new))


def main(top,report):
    bt=top/"frameworks/libs/binary_translation"
    corpus=bt/"cpu_emulation/decoder/arm64_test/arm64_decoder_encodings.txt"
    fp_observer.prepare(bt)
    rows=oracle.read_corpus(corpus)
    chosen,_=descriptors.inventory(rows)
    # Retain decoder/code-generation metadata for reserved memory slots,
    # including synthetic words outside the corpus. This does not schedule
    # their guest execution; the exact active manifest is separate. The
    # old heavy-only layout must not change previously measured raw values.
    memory=next((m for m in descriptors.MODULES if m.__name__=="memory"),None)
    if memory:
        layout,_=memory.layout_inventory(rows)
        for word,f in layout.items():
            if word in chosen and chosen[word]!=f:
                raise ValueError(f"foreign descriptor owns reserved memory word: {word}")
            chosen[word]=f
    report.mkdir(parents=True,exist_ok=True)
    # Deferred encodings deliberately remain unexecuted until their bounded
    # templates are implemented. Their exact words are independently retained.
    (report/"extra-words.txt").write_text("".join(w+" "+f.name+"\n" for w,f in sorted(chosen.items()) if w not in rows))
    tier=bt/"cpu_emulation/heavy_optimizer/arm64/tier_coverage_test.cc"
    replace(tier,'''    if (LiteTranslates(enc)) c.lite++;
    if (HeavyTranslates(enc)) c.heavy++;
  }
  return out;''','''    bool lite = LiteTranslates(enc);
    bool heavy = HeavyTranslates(enc);
    if (lite) c.lite++;
    if (heavy) c.heavy++;
    if (const char* path = std::getenv("DIGITALIS_INSN_TIER_FILE")) {
      std::ofstream receipt(path, std::ios::app);
      receipt << enc_hex << " " << lite << " " << heavy << "\\n";
    }
  }
  if (const char* path = std::getenv("DIGITALIS_INSN_EXTRA_FILE")) {
    std::ifstream extra(path);
    std::ofstream receipt(std::getenv("DIGITALIS_INSN_TIER_FILE"), std::ios::app);
    std::string hex, form;
    while (extra >> hex >> form) {
      auto word = static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16));
      receipt << hex << " " << LiteTranslates(word) << " " << HeavyTranslates(word) << "\\n";
    }
  }
  return out;''')
    decoder=bt/"cpu_emulation/lite_translator/arm64_to_x86_64/decoder_objdump_diff_test.cc"
    replace(decoder,'''    if (DecodeOf(e.enc) == "UNDEF") undefined_now.insert(e.mnemonic);
  }''','''    bool defined = DecodeOf(e.enc) != "UNDEF";
    if (!defined) undefined_now.insert(e.mnemonic);
    if (const char* path = std::getenv("DIGITALIS_INSN_DECODE_FILE")) {
      std::ofstream receipt(path, std::ios::app);
      char hex[9];
      snprintf(hex, sizeof(hex), "%08x", e.enc);
      receipt << hex << " " << defined << "\\n";
    }
  }
  if (const char* path = std::getenv("DIGITALIS_INSN_EXTRA_FILE")) {
    std::ifstream extra(path);
    std::ofstream receipt(std::getenv("DIGITALIS_INSN_DECODE_FILE"), std::ios::app);
    std::string hex, form;
    while (extra >> hex >> form) {
      auto word = static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16));
      receipt << hex << " " << (DecodeOf(word) != "UNDEF") << "\\n";
    }
  }''')
    for name in ("tiers.txt","decode.txt"):
        if (report/name).exists():
            raise ValueError("refusing to append to stale inventory: "+name)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("top", type=Path)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    main(args.top.resolve(), args.report.resolve())
