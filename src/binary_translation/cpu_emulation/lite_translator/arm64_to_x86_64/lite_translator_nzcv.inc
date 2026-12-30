// Textual fragment of class LiteTranslator; included by lite_translator.h
// inside the class body. Not a standalone header -- no include guards on
// purpose (no #ifndef / #include / namespace). See lite_translator.h.
//
// Family: guest NZCV kept in the host EFLAGS.
//
// A flag-setting instruction leaves its result in EFLAGS and does not write
// ThreadState::cpu.flags. The next instructions may test EFLAGS as long as
// what they emit leaves them alone. Before anything else is emitted the flags
// go to memory, unless the guest code ahead overwrites them unread.

  enum class NzcvKind : uint8_t {
    kMemory,     // ThreadState::cpu.flags is current, EFLAGS means nothing.
    kAdd,        // ADD, AND: CF is the guest carry.
    kSub,        // SUB, CMP: CF is the inverted guest carry.
    kFp,         // UCOMIS n, m.
    kFpSwapped,  // UCOMIS m, n.
  };
  // Outcomes of an FP comparison that are still possible on this path.
  static constexpr uint8_t kFpGt = 1, kFpLt = 2, kFpEq = 4, kFpUo = 8, kFpAny = 15;
  struct Nzcv {
    NzcvKind kind = NzcvKind::kMemory;
    uint8_t outcomes = kFpAny;
  };

  bool HasHostNzcv() const { return nzcv_.kind != NzcvKind::kMemory; }

  uint32_t GuestInsnAt(GuestAddr pc) const {
    uint32_t insn;
    memcpy(&insn, GetInsnPtr(pc), sizeof(insn));
    return insn;
  }

  // Encoding classes of the A64 instructions that write or read NZCV.
  static bool WritesNzcvOnly(uint32_t insn) {
    return (insn & 0x3F80'0000) == 0x3100'0000 ||  // ADDS/SUBS (immediate)
           (insn & 0x3F20'0000) == 0x2B00'0000 ||  // ADDS/SUBS (shifted register)
           (insn & 0x3FE0'0000) == 0x2B20'0000 ||  // ADDS/SUBS (extended register)
           (insn & 0x7F80'0000) == 0x7200'0000 ||  // ANDS (immediate)
           (insn & 0x7F00'0000) == 0x6A00'0000 ||  // ANDS/BICS (shifted register)
           (insn & 0xFF20'FC07) == 0x1E20'2000;    // FCMP/FCMPE
  }
  static bool IsCondBranch(uint32_t insn) { return (insn & 0xFF00'0010) == 0x5400'0000; }
  static bool IsCondSelect(uint32_t insn) { return (insn & 0x3FE0'0800) == 0x1A80'0000; }
  static bool IsFpCondSelect(uint32_t insn) { return (insn & 0xFF20'0C00) == 0x1E20'0C00; }
  static bool IsCondCompare(uint32_t insn) { return (insn & 0x3FE0'0410) == 0x3A40'0000; }
  static bool IsFpCondCompare(uint32_t insn) { return (insn & 0xFF20'0C00) == 0x1E20'0400; }
  static bool IsAddSubWithCarry(uint32_t insn) { return (insn & 0x1FE0'FC00) == 0x1A00'0000; }

  // Neither touches NZCV nor leaves the straight path. Whatever is not known
  // to qualify does not.
  static bool PassesNzcv(uint32_t insn) {
    if ((insn & 0x1C00'0000) == 0x1000'0000) return true;  // Data processing, immediate.
    if ((insn & 0x0A00'0000) == 0x0800'0000) return true;  // Loads and stores.
    if ((insn & 0x0E00'0000) == 0x0A00'0000) {             // Data processing, register.
      // All of carry, RMIF/SETF, conditional compare and select have bits 28:24 = 11010 and
      // 23:21 != 11x; 11x are the two- and one-source operations.
      return (insn & 0x1F00'0000) != 0x1A00'0000 || (insn & 0x00C0'0000) == 0x00C0'0000;
    }
    if ((insn & 0x0E00'0000) == 0x0E00'0000) {  // SIMD and FP.
      return !IsFpCondSelect(insn) && !IsFpCondCompare(insn);
    }
    return false;
  }

  // Whether the flags on entry to pc are overwritten before anything reads
  // them or leaves the region. Only guest code of this region is examined, so
  // the answer lives as long as the region does.
  bool IsNzcvDeadAt(GuestAddr pc) const {
    constexpr int kMaxInsns = 24;
    for (int i = 0; i < kMaxInsns && pc >= start_pc_ && pc < params_.end_pc; i++, pc += 4) {
      const uint32_t insn = GuestInsnAt(pc);
      if (WritesNzcvOnly(insn)) return true;
      if (!PassesNzcv(insn)) return false;
    }
    return false;
  }

  // Condition of the first conditional instruction after pc on the straight path.
  std::optional<Decoder::Condition> NextTestedCondition(GuestAddr pc) const {
    constexpr int kMaxInsns = 8;
    for (int i = 0; i < kMaxInsns && pc < params_.end_pc; i++, pc += 4) {
      const uint32_t insn = GuestInsnAt(pc);
      if (IsCondBranch(insn)) return static_cast<Decoder::Condition>(insn & 0xF);
      if (IsCondSelect(insn) || IsFpCondSelect(insn) || IsCondCompare(insn) ||
          IsFpCondCompare(insn)) {
        return static_cast<Decoder::Condition>((insn >> 12) & 0xF);
      }
      if (WritesNzcvOnly(insn) || !PassesNzcv(insn)) break;
    }
    return std::nullopt;
  }

  // Instructions whose lowering here emits only moves, LEA and SSE/AVX
  // arithmetic. None of those changes EFLAGS.
  static bool KeepsHostFlags(uint32_t insn) {
    if ((insn & 0x7FE0'FFE0) == 0x2A00'03E0) return true;  // MOV (register)
    if ((insn & 0x1F80'0000) == 0x1280'0000) return ((insn >> 29) & 3) != 3;  // MOVN, MOVZ
    if ((insn & 0x1F00'0000) == 0x1000'0000) return true;  // ADR, ADRP
    if ((insn & 0x3F80'0000) == 0x1100'0000) return true;  // ADD/SUB (immediate)
    if ((insn & 0x7FE0'0000) == 0x0B00'0000) return ((insn >> 10) & 0x3F) <= 3;  // ADD, LSL #0-3
    // Match our exact ADD extended-register LEA path; MOVSX/MOVZX/LEA preserve EFLAGS.
    if ((insn & 0x7FE0'0000) == 0x0B20'0000) {
      const unsigned shift = (insn >> 10) & 7;
      return shift > 0 && shift <= 3;
    }
    if ((insn & 0xFFA0'0C00) == 0x1E20'0800) {  // FMUL, FADD, FSUB (S, D)
      const uint32_t opcode = (insn >> 12) & 0xF;
      return opcode == 0b0000 || opcode == 0b0010 || opcode == 0b0011;
    }
    if ((insn & 0xFFC0'0000) == 0x1F40'0000) {  // FMADD, FMSUB, FNMADD (D)
      // FNMSUB tests FPCR.FZ, which changes EFLAGS.
      return (insn & 0x0020'8000) != 0x0020'8000 && host_platform::kHasFMA;
    }
    return false;
  }

  // Call before each instruction is decoded.
  void PrepareNzcv() {
    if (!HasHostNzcv()) return;
    const uint32_t insn = GuestInsnAt(pc_);
    if (IsCondBranch(insn) || IsCondSelect(insn) || IsFpCondSelect(insn) || IsCondCompare(insn) ||
        KeepsHostFlags(insn)) {
      return;
    }
    // ADC and SBC change EFLAGS after reading the carry.
    if (IsAddSubWithCarry(insn) && !IsFpNzcv() &&
        ((insn & 0x2000'0000) != 0 || IsNzcvDeadAt(pc_ + 4))) {
      return;
    }
    SpillNzcv();
  }

  bool IsFpNzcv() const {
    return nzcv_.kind == NzcvKind::kFp || nzcv_.kind == NzcvKind::kFpSwapped;
  }

  void SetHostNzcv(NzcvKind kind, uint8_t outcomes = kFpAny) { nzcv_ = {kind, outcomes}; }

  // Give up EFLAGS. Writes ThreadState::cpu.flags unless nothing reads it.
  void SpillNzcv() {
    if (HasHostNzcv() && !IsNzcvDeadAt(pc_)) StoreHostNzcv();
    nzcv_ = {};
  }

  // ThreadState::cpu.flags = the guest flags in EFLAGS. Clobbers RAX and EFLAGS.
  void StoreHostNzcv() {
    if (!IsFpNzcv()) {
      EmitStoreArmNZCV(nzcv_.kind == NzcvKind::kSub);
      return;
    }
    const bool swapped = nzcv_.kind == NzcvKind::kFpSwapped;
    // The order matters: unordered sets ZF and CF too.
    const struct {
      uint8_t outcome;
      uint16_t value;
      Condition when;
    } cases[] = {{kFpUo, kFlagsFpUnordered, Condition::kParityEven},
                 {kFpEq, kFlagsFpEqual, Condition::kEqual},
                 {swapped ? kFpGt : kFpLt,
                  swapped ? kFlagsFpGreater : kFlagsFpLess,
                  Condition::kBelow},
                 {swapped ? kFpLt : kFpGt,
                  swapped ? kFlagsFpLess : kFlagsFpGreater,
                  Condition::kAbove}};
    // No outcome is left on a path that cannot be taken.
    uint8_t left = nzcv_.outcomes ? nzcv_.outcomes : kFpAny;
    Assembler::Label* done = as_.MakeLabel();
    for (const auto& c : cases) {
      if ((left & c.outcome) == 0) continue;
      left &= ~c.outcome;
      as_.Movl(Assembler::rax, static_cast<int32_t>(c.value));  // Leaves EFLAGS alone.
      if (left == 0) break;
      as_.Jcc(c.when, *done);
    }
    as_.Bind(done);
    as_.Movw({.base = Assembler::rbp, .disp = offsetof(ThreadState, cpu.flags)}, Assembler::rax);
  }

  // FP comparison outcomes that satisfy an Arm condition.
  static constexpr uint8_t FpOutcomes(Decoder::Condition cond) {
    switch (cond) {
      case Decoder::Condition::kEq: return kFpEq;
      case Decoder::Condition::kNe: return kFpAny & ~kFpEq;
      case Decoder::Condition::kCs:
      case Decoder::Condition::kPl: return kFpAny & ~kFpLt;
      case Decoder::Condition::kCc:
      case Decoder::Condition::kMi: return kFpLt;
      case Decoder::Condition::kVs: return kFpUo;
      case Decoder::Condition::kVc: return kFpAny & ~kFpUo;
      case Decoder::Condition::kHi: return kFpGt | kFpUo;
      case Decoder::Condition::kLs: return kFpLt | kFpEq;
      case Decoder::Condition::kGe: return kFpGt | kFpEq;
      case Decoder::Condition::kLt: return kFpLt | kFpUo;
      case Decoder::Condition::kGt: return kFpGt;
      case Decoder::Condition::kLe: return kFpAny & ~kFpGt;
      default: return kFpAny;
    }
  }

  // Whether testing cond after UCOMIS m, n takes one jump where UCOMIS n, m takes two.
  static constexpr bool PrefersSwappedCompare(Decoder::Condition cond) {
    return cond == Decoder::Condition::kMi || cond == Decoder::Condition::kPl ||
           cond == Decoder::Condition::kCc || cond == Decoder::Condition::kCs ||
           cond == Decoder::Condition::kHi || cond == Decoder::Condition::kLs;
  }

  // The x86 condition equivalent to cond for the flags in EFLAGS, if there is a single one.
  std::optional<Condition> HostCondition(Decoder::Condition cond) const {
    using C = Decoder::Condition;
    const bool sub = nzcv_.kind == NzcvKind::kSub;
    if (IsFpNzcv()) {
      const bool swapped = nzcv_.kind == NzcvKind::kFpSwapped;
      switch (cond) {
        case C::kVs: return Condition::kParityEven;
        case C::kVc: return Condition::kParityOdd;
        case C::kMi:
        case C::kCc: if (swapped) return Condition::kAbove; break;
        case C::kPl:
        case C::kCs: if (swapped) return Condition::kBelowEqual; break;
        case C::kLs: if (swapped) return Condition::kAboveEqual; break;
        case C::kHi: if (swapped) return Condition::kBelow; break;
        case C::kGe: if (!swapped) return Condition::kAboveEqual; break;
        case C::kLt: if (!swapped) return Condition::kBelow; break;
        case C::kGt: if (!swapped) return Condition::kAbove; break;
        case C::kLe: if (!swapped) return Condition::kBelowEqual; break;
        default: break;
      }
      return std::nullopt;
    }
    return IntegerHostCondition(cond, sub);
  }

  static std::optional<Condition> IntegerHostCondition(Decoder::Condition cond, bool sub) {
    using C = Decoder::Condition;
    switch (cond) {
      case C::kEq: return Condition::kEqual;
      case C::kNe: return Condition::kNotEqual;
      case C::kCs: return sub ? Condition::kAboveEqual : Condition::kBelow;
      case C::kCc: return sub ? Condition::kBelow : Condition::kAboveEqual;
      case C::kMi: return Condition::kNegative;
      case C::kPl: return Condition::kPositiveOrZero;
      case C::kVs: return Condition::kOverflow;
      case C::kVc: return Condition::kNoOverflow;
      case C::kHi: if (sub) return Condition::kAbove; break;
      case C::kLs: if (sub) return Condition::kBelowEqual; break;
      case C::kGe: return Condition::kGreaterEqual;
      case C::kLt: return Condition::kLess;
      case C::kGt: return Condition::kGreater;
      case C::kLe: return Condition::kLessEqual;
      default: break;
    }
    return std::nullopt;
  }

  // Jump to not_met unless cond holds for the flags in EFLAGS, which stay as they are.
  void EmitJumpIfHostCondNotMet(Decoder::Condition cond, const Assembler::Label& not_met) {
    using C = Decoder::Condition;
    if (cond == C::kAl || cond == C::kNv) return;
    if (auto host = HostCondition(cond)) {
      as_.Jcc(ToReverseCond(*host), not_met);
      return;
    }
    if (!IsFpNzcv()) {
      // HI and LS after an addition: C is CF.
      if (cond == C::kHi) {
        as_.Jcc(Condition::kAboveEqual, not_met);
        as_.Jcc(Condition::kEqual, not_met);
      } else {
        CHECK(cond == C::kLs);
        Assembler::Label* met = as_.MakeLabel();
        as_.Jcc(Condition::kAboveEqual, *met);
        as_.Jcc(Condition::kNotEqual, not_met);
        as_.Bind(met);
      }
      return;
    }
    // Take unordered out first; the ordered outcomes then have a condition of their own.
    const uint8_t wanted = FpOutcomes(cond);
    const bool swapped = nzcv_.kind == NzcvKind::kFpSwapped;
    Assembler::Label* met = as_.MakeLabel();
    as_.Jcc(Condition::kParityEven, (wanted & kFpUo) ? *met : not_met);
    Condition fails;
    switch (wanted & ~kFpUo) {
      case kFpEq: fails = Condition::kNotEqual; break;
      case kFpGt | kFpLt: fails = Condition::kEqual; break;
      case kFpGt: fails = swapped ? Condition::kAboveEqual : Condition::kBelowEqual; break;
      case kFpLt: fails = swapped ? Condition::kBelowEqual : Condition::kAboveEqual; break;
      case kFpGt | kFpEq: fails = swapped ? Condition::kAbove : Condition::kBelow; break;
      case kFpLt | kFpEq: fails = swapped ? Condition::kBelow : Condition::kAbove; break;
      default: LOG_ALWAYS_FATAL("unexpected FP condition");
    }
    as_.Jcc(fails, not_met);
    as_.Bind(met);
  }

  // EFLAGS = an immediate NZCV, in the convention of nzcv_.kind (not for FP).
  void EmitSetHostNzcv(uint8_t nzcv) {
    EmitSetHostNzcvImmediate(nzcv, nzcv_.kind == NzcvKind::kSub);
  }

  // Explicit convention is needed by out-of-line paths emitted after the
  // region: nzcv_ then describes the region end, not the earlier CCMP.
  void EmitSetHostNzcvImmediate(uint8_t nzcv, bool invert_carry) {
    bool carry = nzcv & 0b0010;
    if (invert_carry) carry = !carry;
    // SAHF loads SF, ZF and CF from AH. It leaves OF, which the ADD sets from AL.
    const int32_t value = ((nzcv & 0b1000) ? 0x8000 : 0) | ((nzcv & 0b0100) ? 0x4000 : 0) |
                          (carry ? 0x100 : 0) | ((nzcv & 0b0001) ? 1 : 0);
    as_.Movl(Assembler::rax, value);
    as_.Addb(Assembler::rax, int8_t{0x7f});
    as_.Sahf();
  }
