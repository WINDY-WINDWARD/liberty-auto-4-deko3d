#include "spirv_rewrite.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gta4::deko3d {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

enum : uint16_t {
  kOpUndef = 1,
  kOpName = 5,
  kOpMemberName = 6,
  kOpExtension = 10,
  kOpExtInstImport = 11,
  kOpExtInst = 12,
  kOpMemoryModel = 14,
  kOpEntryPoint = 15,
  kOpExecutionMode = 16,
  kOpCapability = 17,
  kOpTypeVoid = 19,
  kOpTypeBool = 20,
  kOpTypeInt = 21,
  kOpTypeFloat = 22,
  kOpTypeVector = 23,
  kOpTypeMatrix = 24,
  kOpTypeImage = 25,
  kOpTypeSampler = 26,
  kOpTypeSampledImage = 27,
  kOpTypeArray = 28,
  kOpTypeRuntimeArray = 29,
  kOpTypeStruct = 30,
  kOpTypePointer = 32,
  kOpTypeFunction = 33,
  kOpConstantTrue = 41,
  kOpConstantFalse = 42,
  kOpConstant = 43,
  kOpConstantComposite = 44,
  kOpConstantNull = 46,
  kOpSpecConstantTrue = 48,
  kOpSpecConstantFalse = 49,
  kOpSpecConstant = 50,
  kOpSpecConstantComposite = 51,
  kOpSpecConstantOp = 52,
  kOpFunction = 54,
  kOpFunctionParameter = 55,
  kOpFunctionEnd = 56,
  kOpFunctionCall = 57,
  kOpVariable = 59,
  kOpLoad = 61,
  kOpStore = 62,
  kOpAccessChain = 65,
  kOpInBoundsAccessChain = 66,
  kOpDecorate = 71,
  kOpMemberDecorate = 72,
  kOpVectorExtractDynamic = 77,
  kOpVectorShuffle = 79,
  kOpCompositeConstruct = 80,
  kOpCompositeExtract = 81,
  kOpCompositeInsert = 82,
  kOpSampledImage = 86,
  kOpImageSampleImplicitLod = 87,
  kOpImageSampleExplicitLod = 88,
  kOpImageQuerySizeLod = 103,
  kOpConvertFToU = 109,
  kOpConvertUToPtr = 120,
  kOpConvertFToS = 110,
  kOpConvertSToF = 111,
  kOpConvertUToF = 112,
  kOpUConvert = 113,
  kOpSConvert = 114,
  kOpBitcast = 124,
  kOpIAdd = 128,
  kOpFAdd = 129,
  kOpFSub = 131,
  kOpIMul = 132,
  kOpLogicalOr = 166,
  kOpSelect = 169,
  kOpIEqual = 170,
  kOpINotEqual = 171,
  kOpULessThan = 176,
  kOpSLessThan = 177,
  kOpShiftLeftLogical = 196,
  kOpShiftRightLogical = 194,
  kOpBitwiseAnd = 199,
  kOpPhi = 245,
  kOpLoopMerge = 246,
  kOpSelectionMerge = 247,
  kOpLabel = 248,
  kOpBranch = 249,
  kOpBranchConditional = 250,
  kOpSwitch = 251,
  kOpKill = 252,
  kOpReturn = 253,
  kOpReturnValue = 254,
};

struct Inst {
  uint16_t op = 0;
  std::vector<uint32_t> w;
};

bool ParseModule(std::span<const uint32_t> in, uint32_t hdr[5], std::vector<Inst>& ops) {
  if (in.size() < 5 || in[0] != kSpirvMagic) return false;
  for (int i = 0; i < 5; ++i) hdr[i] = in[i];
  ops.clear();
  size_t i = 5;
  while (i < in.size()) {
    const uint32_t first = in[i];
    const uint32_t cnt = first >> 16;
    const uint16_t op = uint16_t(first & 0xFFFFu);
    if (!cnt || i + cnt > in.size()) return false;
    Inst inst;
    inst.op = op;
    inst.w.assign(in.begin() + i + 1, in.begin() + i + cnt);
    ops.push_back(std::move(inst));
    i += cnt;
  }
  return true;
}

struct InstrRefs {
  uint32_t def = 0;
  std::vector<uint32_t> refs;
  uint8_t marker = 0;  // 1 = Decorate, 2 = MemberDecorate
};

bool InstrInfo(uint16_t op, const std::vector<uint32_t>& a, InstrRefs& out) {
  out.def = 0;
  out.refs.clear();
  out.marker = 0;
  const size_t n = a.size();
  auto ids_from = [&](size_t from, size_t step = 1) {
    for (size_t i = from; i < n; i += step) out.refs.push_back(uint32_t(i));
  };
  switch (op) {
    case kOpUndef:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      return true;
    case kOpExtension:
    case kOpMemoryModel:
    case kOpCapability:
      return true;
    case kOpExtInstImport:
      if (n < 1) return false;
      out.def = a[0];
      return true;
    case kOpExtInst:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2};
      ids_from(4);
      return true;
    case kOpEntryPoint: {
      if (n < 2) return false;
      size_t j = 2;
      while (j < n) {
        const uint32_t v = a[j++];
        if ((v & 0xFFu) == 0 || (v & 0xFF00u) == 0 || (v & 0xFF0000u) == 0 ||
            (v & 0xFF000000u) == 0)
          break;
      }
      out.refs.push_back(1);
      for (size_t k = j; k < n; ++k) out.refs.push_back(uint32_t(k));
      return true;
    }
    case kOpExecutionMode:
      if (n < 1) return false;
      out.refs = {0};
      return true;
    case kOpTypeVoid:
    case kOpTypeBool:
    case kOpTypeInt:
    case kOpTypeFloat:
    case kOpTypeSampler:
      if (n < 1) return false;
      out.def = a[0];
      return true;
    case kOpTypeVector:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 3) out.refs = {1};
      return true;
    case kOpTypeSampledImage:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 2) out.refs = {1};
      return true;
    case kOpTypeMatrix:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 3) out.refs = {1, 2};
      return true;
    case kOpTypeImage:
    case kOpTypeRuntimeArray:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 2) out.refs = {1};
      return true;
    case kOpTypeArray:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 3) out.refs = {1, 2};
      return true;
    case kOpTypeStruct:
    case kOpTypeFunction:
      if (n < 1) return false;
      out.def = a[0];
      ids_from(1);
      return true;
    case kOpTypePointer:
      if (n < 1) return false;
      out.def = a[0];
      if (n >= 3) out.refs = {2};
      return true;
    case kOpConstantTrue:
    case kOpConstantFalse:
    case kOpConstant:
    case kOpConstantNull:
    case kOpSpecConstantTrue:
    case kOpSpecConstantFalse:
    case kOpSpecConstant:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      return true;
    case kOpConstantComposite:
    case kOpSpecConstantComposite:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      ids_from(2);
      return true;
    case kOpSpecConstantOp:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      ids_from(3);
      return true;
    case kOpFunction:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 3};
      return true;
    case kOpFunctionParameter:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      return true;
    case kOpFunctionEnd:
      return true;
    case kOpFunctionCall:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0, 2};
      ids_from(3);
      return true;
    case kOpVariable:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      if (n > 3) out.refs.push_back(3);
      return true;
    case kOpLoad:
      if (n < 3) return false;
      out.def = a[1];
      out.refs = {0, 2};
      return true;
    case kOpStore:
      if (n < 2) return false;
      out.refs = {0, 1};
      return true;
    case kOpAccessChain:
    case kOpInBoundsAccessChain:
      if (n < 3) return false;
      out.def = a[1];
      out.refs = {0, 2};
      ids_from(3);
      return true;
    case kOpDecorate:
      out.marker = 1;
      return true;
    case kOpMemberDecorate:
      out.marker = 2;
      return true;
    case kOpVectorExtractDynamic:
      if (n < 3) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpVectorShuffle:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpCompositeConstruct:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      ids_from(2);
      return true;
    case kOpCompositeExtract:
      if (n < 3) return false;
      out.def = a[1];
      out.refs = {0, 2};
      return true;
    case kOpCompositeInsert:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpSampledImage:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpImageSampleImplicitLod:
    case kOpImageSampleExplicitLod:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      if (n > 4) ids_from(5);
      return true;
    case kOpImageQuerySizeLod:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpConvertFToU:
    case kOpConvertUToPtr:
    case kOpConvertFToS:
    case kOpConvertSToF:
    case kOpConvertUToF:
    case kOpUConvert:
    case kOpSConvert:
    case kOpBitcast:
    case 115:
    case 116:
    case 117:
    case 126:
    case 127:
    case 154:
    case 156:
    case 168:
    case 198:
    case 200:
    case 201:
      if (n < 3) return false;
      out.def = a[1];
      out.refs = {0, 2};
      return true;
    case kOpIAdd:
    case kOpFAdd:
    case 130:
    case kOpFSub:
    case kOpIMul:
    case 133:
    case 134:
    case 135:
    case 136:
    case 137:
    case 138:
    case 139:
    case 140:
    case 141:
    case 142:
    case 143:
    case 144:
    case 145:
    case 146:
    case 147:
    case 148:
    case 149:
    case 150:
    case 151:
    case 152:
    case 153:
    case 155:
    case 157:
    case 158:
    case 159:
    case 160:
    case 161:
    case 162:
    case 163:
    case 164:
    case 165:
    case kOpLogicalOr:
    case 167:
    case 170:
    case kOpINotEqual:
    case 172:
    case 173:
    case 174:
    case 175:
    case kOpULessThan:
    case kOpSLessThan:
    case 178:
    case 179:
    case 180:
    case 181:
    case 182:
    case 183:
    case 184:
    case 185:
    case 186:
    case 187:
    case 188:
    case 189:
    case 190:
    case 191:
    case 192:
    case 193:
    case 194:
    case 195:
    case kOpShiftLeftLogical:
    case 197:
    case kOpBitwiseAnd:
      if (n < 4) return false;
      out.def = a[1];
      out.refs = {0, 2, 3};
      return true;
    case kOpSelect:
      if (n < 5) return false;
      out.def = a[1];
      out.refs = {0, 2, 3, 4};
      return true;
    case kOpPhi:
      if (n < 2) return false;
      out.def = a[1];
      out.refs = {0};
      ids_from(2);
      return true;
    case kOpLoopMerge:
      if (n < 2) return false;
      out.refs = {0, 1};
      return true;
    case kOpSelectionMerge:
      if (n < 1) return false;
      out.refs = {0};
      return true;
    case kOpLabel:
      if (n < 1) return false;
      out.def = a[0];
      return true;
    case kOpBranch:
      if (n < 1) return false;
      out.refs = {0};
      return true;
    case kOpBranchConditional:
      if (n < 3) return false;
      out.refs = {0, 1, 2};
      return true;
    case kOpSwitch:
      if (n < 2) return false;
      out.refs = {0, 1};
      for (size_t i = 3; i < n; i += 2) out.refs.push_back(uint32_t(i));
      return true;
    case kOpKill:
    case kOpReturn:
      return true;
    case kOpReturnValue:
      if (n < 1) return false;
      out.refs = {0};
      return true;
    default:
      return false;
  }
}

enum class TypeKind : uint8_t {
  kNone,
  kVoid,
  kBool,
  kInt,
  kFloat,
  kVector,
  kImage,
  kSampler,
  kSampledImage,
  kArray,
  kRuntimeArray,
  kStruct,
  kPointer,
  kFunction,
};

struct TypeDesc {
  TypeKind kind = TypeKind::kNone;
  std::vector<uint32_t> f;
};

struct Module {
  std::vector<TypeDesc> types;
  std::vector<uint32_t> rtype;
  std::vector<uint8_t> var_storage;
  std::vector<uint8_t> has_const;
  std::vector<uint64_t> const_val;
  std::vector<uint8_t> has_def;
  uint32_t bound = 0;

  static bool HasResultType(uint16_t op) {
    if (op == kOpExtInstImport || op == kOpLabel || op == kOpName || op == kOpMemberName)
      return false;
    if (op >= kOpTypeVoid && op <= kOpTypeFunction) return false;
    return true;
  }

  void Build(const std::vector<Inst>& ops, uint32_t id_bound) {
    bound = id_bound;
    types.assign(bound, TypeDesc{});
    rtype.assign(bound, 0);
    var_storage.assign(bound, 0);
    has_const.assign(bound, 0);
    const_val.assign(bound, 0);
    has_def.assign(bound, 0);
    for (const Inst& inst : ops) {
      InstrRefs info;
      if (!InstrInfo(inst.op, inst.w, info)) continue;
      const auto& a = inst.w;
      const uint32_t rid = info.def;
      if (rid && rid < bound) {
        has_def[rid] = 1;
        if (HasResultType(inst.op) && !a.empty()) rtype[rid] = a[0];
      }
      switch (inst.op) {
        case kOpTypePointer:
          if (rid < bound && a.size() >= 3) types[rid] = {TypeKind::kPointer, {a[1], a[2]}};
          break;
        case kOpTypeVector:
          if (rid < bound && a.size() >= 3) types[rid] = {TypeKind::kVector, {a[1], a[2]}};
          break;
        case kOpTypeFloat:
          if (rid < bound && a.size() >= 2) types[rid] = {TypeKind::kFloat, {a[1]}};
          break;
        case kOpTypeInt:
          if (rid < bound && a.size() >= 3) types[rid] = {TypeKind::kInt, {a[1], a[2]}};
          break;
        case kOpTypeBool:
          if (rid < bound) types[rid] = {TypeKind::kBool, {}};
          break;
        case kOpTypeVoid:
          if (rid < bound) types[rid] = {TypeKind::kVoid, {}};
          break;
        case kOpTypeImage:
          if (rid < bound && a.size() >= 2)
            types[rid] = {TypeKind::kImage, {a.begin() + 1, a.end()}};
          break;
        case kOpTypeSampledImage:
          if (rid < bound && a.size() >= 2) types[rid] = {TypeKind::kSampledImage, {a[1]}};
          break;
        case kOpTypeSampler:
          if (rid < bound) types[rid] = {TypeKind::kSampler, {}};
          break;
        case kOpTypeArray:
          if (rid < bound && a.size() >= 3) types[rid] = {TypeKind::kArray, {a[1], a[2]}};
          break;
        case kOpTypeRuntimeArray:
          if (rid < bound && a.size() >= 2) types[rid] = {TypeKind::kRuntimeArray, {a[1]}};
          break;
        case kOpTypeStruct:
          if (rid < bound) types[rid] = {TypeKind::kStruct, {a.begin() + 1, a.end()}};
          break;
        case kOpTypeFunction:
          if (rid < bound) types[rid] = {TypeKind::kFunction, {a.begin() + 1, a.end()}};
          break;
        case kOpConstant:
          if (rid < bound && a.size() >= 3) {
            uint32_t width = 32;
            if (a[0] < bound && types[a[0]].kind == TypeKind::kInt && !types[a[0]].f.empty())
              width = types[a[0]].f[0];
            uint64_t val = a[2];
            if (width == 64 && a.size() >= 4) val |= uint64_t(a[3]) << 32;
            has_const[rid] = 1;
            const_val[rid] = val;
          }
          break;
        case kOpConstantNull:
          if (rid < bound) { has_const[rid] = 1; const_val[rid] = 0; }
          break;
        case kOpConstantTrue:
        case kOpSpecConstantTrue:
          if (rid < bound) { has_const[rid] = 1; const_val[rid] = 1; }
          break;
        case kOpConstantFalse:
        case kOpSpecConstantFalse:
          if (rid < bound) { has_const[rid] = 1; const_val[rid] = 0; }
          break;
        case kOpVariable:
          if (rid < bound && a.size() >= 3) var_storage[rid] = uint8_t(a[2]);
          break;
        default:
          break;
      }
    }
  }

  bool VecInfo(uint32_t tid, char& comp, uint8_t& count) const {
    if (tid >= types.size()) return false;
    const TypeDesc& t = types[tid];
    auto scalar = [&](uint32_t sid, char& c) -> bool {
      if (sid >= types.size()) return false;
      const TypeDesc& s = types[sid];
      if (s.kind == TypeKind::kFloat && !s.f.empty() && s.f[0] == 32) {
        c = 'f';
        return true;
      }
      if (s.kind == TypeKind::kInt && s.f.size() >= 2 && s.f[0] == 32) {
        c = s.f[1] ? 'i' : 'u';
        return true;
      }
      return false;
    };
    if (scalar(tid, comp)) {
      count = 1;
      return true;
    }
    if (t.kind == TypeKind::kVector && t.f.size() >= 2) {
      if (!scalar(t.f[0], comp)) return false;
      if (t.f[1] < 1 || t.f[1] > 4) return false;
      count = uint8_t(t.f[1]);
      return true;
    }
    return false;
  }
};

struct AddrInfo {
  uint8_t kind = 0;  // 0 none, 1 const, 2 dynamic
  uint8_t bank = 0;
  uint64_t offset = 0;
  uint32_t dyn_index = 0;
};

struct LoadRewrite {
  uint8_t bank = 0;
  uint8_t comp = 0;
  uint8_t count = 1;
  bool is_dyn = false;
  uint32_t dyn_index = 0;
  uint32_t offset = 0;
  uint32_t rty = 0;
  uint32_t res = 0;
};

struct RtLoad {
  uint8_t kind = 0;  // 1 image, 2 sampler
  uint32_t var = 0;
  uint32_t index = 0;
  uint32_t elem = 0;
};

struct BankUbo {
  uint32_t elem = 0;
  uint32_t eptr = 0;
  uint32_t var = 0;
  uint32_t regs = 0;
  bool is_u = false;
};

struct CombinedArray {
  uint32_t arr = 0;
  uint32_t ptr = 0;
  uint32_t var = 0;
  uint32_t elem_ptr = 0;
  uint32_t sampled_ty = 0;
  uint32_t count = 0;
  std::array<uint8_t, 26> stage_slot{};
};

struct Rewriter {
  const Module* m = nullptr;
  const std::vector<Inst>* ops = nullptr;
  uint32_t bound = 0;
  uint32_t uint_t = 0, float_t = 0, bool_t = 0;
  std::string error;

  std::vector<Inst> new_decos;
  std::vector<Inst> const_defs;
  std::vector<Inst> type_defs;
  std::vector<Inst> var_defs;
  std::unordered_map<uint64_t, uint32_t> new_types;
  std::unordered_map<uint64_t, uint32_t> new_consts;

  std::vector<uint8_t> load_mask;
  std::vector<LoadRewrite> load_rewrites;
  std::vector<uint8_t> sample_mask;
  struct SampleRewrite {
    uint32_t res_ty = 0, res = 0;
    uint8_t kind = 0;
    uint8_t stage = 0;
  };
  std::vector<SampleRewrite> sample_rewrites;
  std::vector<uint8_t> sampled_stage;
  std::vector<uint8_t> sampled_kind;
  std::vector<uint8_t> query_mask;
  struct QueryRewrite {
    uint32_t rty = 0, res = 0, lod = 0;
    uint8_t kind = 0;
    uint8_t stage = 0;
  };
  std::vector<QueryRewrite> query_rewrites;

  std::array<BankUbo, 3> bank_ubo{};
  std::array<bool, 3> bank_used{};
  std::array<uint32_t, 3> bank_max_end{};
  std::array<uint8_t, 26> slot_2d{};
  std::array<uint8_t, 26> slot_cube{};
  uint32_t count_2d = 0, count_cube = 0;
  CombinedArray combined[2];
  bool has_combined[2]{};
  bool has_size_ubo = false;
  struct SizeUbo {
    uint32_t elem = 0, eptr = 0, var = 0;
  } size_ubo;
  std::unordered_map<uint64_t, uint32_t> reg_consts;
  std::unordered_map<uint64_t, uint32_t> int_consts;
  uint32_t zero_u = 0;
  std::vector<uint8_t> has_psb_ptr_type;
  std::vector<AddrInfo> psb_addrs;
  std::vector<uint8_t> has_psb_addr;
  std::vector<const Inst*> def_of;

  bool Fail(const std::string& msg) {
    if (error.empty()) error = msg;
    return false;
  }
  uint32_t Alloc() { return bound++; }

  bool IsConst(uint32_t id) const { return id < m->bound && m->has_const[id]; }
  uint64_t ConstVal(uint32_t id) const { return m->const_val[id]; }

  uint32_t TraceDyn(uint32_t x, uint32_t depth = 0) const {
    if (depth > 8 || x >= def_of.size()) return 0;
    const Inst* inst = def_of[x];
    if (!inst) return 0;
    const auto& a = inst->w;
    if (inst->op == kOpBitcast || inst->op == kOpUConvert || inst->op == kOpSConvert)
      return a.size() >= 3 ? TraceDyn(a[2], depth + 1) : 0;
    if (inst->op == kOpIMul && a.size() >= 4) {
      const bool lk = IsConst(a[2]), rk = IsConst(a[3]);
      if (lk && !rk && ConstVal(a[2]) == 16) return a[3];
      if (rk && !lk && ConstVal(a[3]) == 16) return a[2];
    }
    return 0;
  }

  uint32_t ConstUint(uint32_t val) {
    const uint64_t key = (uint64_t(uint_t) << 32) | val;
    auto it = new_consts.find(key);
    if (it != new_consts.end()) return it->second;
    const uint32_t id = Alloc();
    const_defs.push_back(Inst{kOpConstant, {uint_t, id, val}});
    new_consts.emplace(key, id);
    return id;
  }
  uint32_t ConstInt(uint32_t ty, uint32_t val) {
    const uint64_t key = (uint64_t(ty) << 32) | val;
    auto it = new_consts.find(key);
    if (it != new_consts.end()) return it->second;
    const uint32_t id = Alloc();
    const_defs.push_back(Inst{kOpConstant, {ty, id, val}});
    new_consts.emplace(key, id);
    return id;
  }
  uint32_t ConstFloat(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint64_t key = (uint64_t(float_t) << 32) | bits;
    auto it = new_consts.find(key);
    if (it != new_consts.end()) return it->second;
    const uint32_t id = Alloc();
    const_defs.push_back(Inst{kOpConstant, {float_t, id, bits}});
    new_consts.emplace(key, id);
    return id;
  }
  uint32_t ExistingConst(uint32_t ty, uint32_t val) const {
    auto it = new_consts.find((uint64_t(ty) << 32) | val);
    return it != new_consts.end() ? it->second : 0;
  }
  static uint64_t TypeKey(uint8_t kind, uint32_t a, uint32_t b) {
    return (uint64_t(kind) << 60) | (uint64_t(a) << 30) | uint64_t(b);
  }
  uint32_t VecType(uint32_t comp, uint32_t count) {
    for (uint32_t i = 0; i < m->types.size(); ++i) {
      const TypeDesc& t = m->types[i];
      if (t.kind == TypeKind::kVector && t.f.size() >= 2 && t.f[0] == comp && t.f[1] == count)
        return i;
    }
    const uint64_t key = TypeKey(1, comp, count);
    auto it = new_types.find(key);
    if (it != new_types.end()) return it->second;
    const uint32_t id = Alloc();
    new_types.emplace(key, id);
    type_defs.push_back(Inst{kOpTypeVector, {id, comp, count}});
    return id;
  }
  uint32_t ArrayType(uint32_t elem, uint32_t len_const) {
    const uint64_t key = TypeKey(2, elem, len_const);
    auto it = new_types.find(key);
    if (it != new_types.end()) return it->second;
    const uint32_t id = Alloc();
    new_types.emplace(key, id);
    type_defs.push_back(Inst{kOpTypeArray, {id, elem, len_const}});
    return id;
  }
  uint32_t StructType(uint32_t elem) {
    const uint64_t key = TypeKey(3, elem, 0);
    auto it = new_types.find(key);
    if (it != new_types.end()) return it->second;
    const uint32_t id = Alloc();
    new_types.emplace(key, id);
    type_defs.push_back(Inst{kOpTypeStruct, {id, elem}});
    return id;
  }
  uint32_t PtrType(uint32_t storage, uint32_t pointee) {
    const uint64_t key = TypeKey(4, storage, pointee);
    auto it = new_types.find(key);
    if (it != new_types.end()) return it->second;
    const uint32_t id = Alloc();
    new_types.emplace(key, id);
    type_defs.push_back(Inst{kOpTypePointer, {id, storage, pointee}});
    return id;
  }

  bool Run(const Module& mod, const std::vector<Inst>& in_ops, std::vector<Inst>& out_ops,
           SpirvRewriteInfo& info) {
    m = &mod;
    ops = &in_ops;
    bound = mod.bound;
    load_mask.assign(in_ops.size(), 0);
    load_rewrites.assign(in_ops.size(), {});
    sample_mask.assign(in_ops.size(), 0);
    sample_rewrites.assign(in_ops.size(), {});
    sampled_stage.assign(mod.bound, 0xFF);
    sampled_kind.assign(mod.bound, 0xFF);
    query_mask.assign(in_ops.size(), 0);
    query_rewrites.assign(in_ops.size(), {});
    slot_2d.fill(0xFF);
    slot_cube.fill(0xFF);
    def_of.assign(mod.bound, nullptr);
    for (const Inst& inst : in_ops) {
      InstrRefs ir;
      if (!InstrInfo(inst.op, inst.w, ir)) return Fail("unknown opcode");
      if (ir.def && ir.def < mod.bound) def_of[ir.def] = &inst;
    }
    for (uint32_t i = 0; i < mod.types.size(); ++i) {
      const TypeDesc& t = mod.types[i];
      if (t.kind == TypeKind::kInt && t.f.size() >= 2 && t.f[0] == 32 && t.f[1] == 0 && !uint_t)
        uint_t = i;
      if (t.kind == TypeKind::kFloat && !t.f.empty() && t.f[0] == 32 && !float_t) float_t = i;
      if (t.kind == TypeKind::kBool && !bool_t) bool_t = i;
    }
    if (!uint_t || !float_t || !bool_t) return Fail("missing core types");

    // ---------------- Pass A: constant banks -> UBOs ----------------
    std::vector<uint8_t> is_push(mod.bound, 0);
    for (uint32_t i = 0; i < mod.bound; ++i)
      if (mod.var_storage[i] == 9) is_push[i] = 1;
    std::vector<int8_t> bank_ptr(mod.bound, -1);
    for (const Inst& inst : in_ops) {
      if ((inst.op == kOpAccessChain || inst.op == kOpInBoundsAccessChain) && inst.w.size() == 4 &&
          inst.w[2] < is_push.size() && is_push[inst.w[2]]) {
        const uint32_t idx_id = inst.w[3];
        if (!IsConst(idx_id)) return Fail("push member not constant");
        const uint64_t v = ConstVal(idx_id);
        if (v > 2) return Fail("push member index out of range");
        bank_ptr[inst.w[1]] = int8_t(v);
      }
    }
    std::vector<int8_t> bank_base(mod.bound, -1);
    for (const Inst& inst : in_ops) {
      if (inst.op == kOpLoad && inst.w.size() >= 3 && inst.w[2] < bank_ptr.size() &&
          bank_ptr[inst.w[2]] >= 0) {
        bank_base[inst.w[1]] = bank_ptr[inst.w[2]];
      }
    }
    std::vector<AddrInfo> addr(mod.bound);
    for (const Inst& inst : in_ops) {
      if (inst.op != kOpIAdd || inst.w.size() < 4) continue;
      const uint32_t l = inst.w[2], r = inst.w[3];
      int8_t bank = -1;
      uint32_t other = 0;
      if (l < bank_base.size() && bank_base[l] >= 0) { bank = bank_base[l]; other = r; }
      else if (r < bank_base.size() && bank_base[r] >= 0) { bank = bank_base[r]; other = l; }
      if (bank < 0) continue;
      AddrInfo info_a{};
      info_a.bank = uint8_t(bank);
      if (IsConst(other)) {
        info_a.kind = 1;
        info_a.offset = ConstVal(other);
      } else {
        const uint32_t ix = TraceDyn(other);
        if (!ix) return Fail("unsupported dynamic offset expression");
        info_a.kind = 2;
        info_a.dyn_index = ix;
      }
      addr[inst.w[1]] = info_a;
    }
    has_psb_ptr_type.assign(mod.bound, 0);
    for (uint32_t i = 0; i < mod.types.size(); ++i) {
      const TypeDesc& t = mod.types[i];
      if (t.kind == TypeKind::kPointer && !t.f.empty() && t.f[0] == 5349)
        has_psb_ptr_type[i] = 1;
    }
    psb_addrs.assign(mod.bound, {});
    has_psb_addr.assign(mod.bound, 0);
    for (const Inst& inst : in_ops) {
      InstrRefs ir;
      if (!InstrInfo(inst.op, inst.w, ir)) continue;
      const uint32_t rid = ir.def;
      if (!rid || rid >= mod.bound) continue;
      const uint32_t rty = mod.rtype[rid];
      if (rty >= has_psb_ptr_type.size() || !has_psb_ptr_type[rty]) continue;
      if ((inst.op != kOpBitcast && inst.op != kOpConvertUToPtr) || inst.w.size() < 3)
        return Fail("mallocated PSB pointer");
      const uint32_t src = inst.w[2];
      if (src < addr.size() && addr[src].kind) {
        psb_addrs[rid] = addr[src];
      } else if (src < bank_base.size() && bank_base[src] >= 0) {
        psb_addrs[rid] = {1, uint8_t(bank_base[src]), 0, 0};
      } else {
        return Fail("PSB pointer from unknown source");
      }
      has_psb_addr[rid] = 1;
    }
    for (const Inst& inst : in_ops) {
      InstrRefs ir;
      if (!InstrInfo(inst.op, inst.w, ir)) continue;
      for (uint32_t ri : ir.refs) {
        if (ri >= inst.w.size()) continue;
        const uint32_t v = inst.w[ri];
        if (v < has_psb_addr.size() && has_psb_addr[v]) {
          if (inst.op == kOpLoad && ri == 2) continue;
          return Fail("PSB pointer has unexpected consumer");
        }
      }
    }
    for (size_t i = 0; i < in_ops.size(); ++i) {
      const Inst& inst = in_ops[i];
      if (inst.op != kOpLoad || inst.w.size() < 3) continue;
      const uint32_t ptr = inst.w[2];
      if (ptr >= has_psb_addr.size() || !has_psb_addr[ptr]) continue;
      const AddrInfo& ai = psb_addrs[ptr];
      char comp = 0;
      uint8_t count = 0;
      if (!mod.VecInfo(inst.w[0], comp, count)) return Fail("unsupported PSB load type");
      if (comp == 'i') return Fail("signed PSB load");
      LoadRewrite lr;
      lr.bank = ai.bank;
      lr.comp = uint8_t(comp);
      lr.count = count;
      lr.offset = uint32_t(ai.offset);
      lr.rty = inst.w[0];
      lr.res = inst.w[1];
      const uint32_t bank_bytes = ai.bank == 2 ? 1280u : 4096u;
      if (ai.kind == 2) {
        if (ai.bank == 2) return Fail("dynamic shared bank load");
        if (!(comp == 'f' && count == 4)) return Fail("dynamic non-v4 load");
        if (ai.dyn_index >= mod.rtype.size()) return Fail("dynamic index id");
        const uint32_t ix_ty = mod.rtype[ai.dyn_index];
        if (ix_ty >= mod.types.size() || mod.types[ix_ty].kind != TypeKind::kInt ||
            mod.types[ix_ty].f.size() < 1 || mod.types[ix_ty].f[0] != 32)
          return Fail("dynamic index type");
        lr.is_dyn = true;
        lr.dyn_index = ai.dyn_index;
        bank_max_end[ai.bank] = bank_bytes;
      } else {
        if (ai.offset & 3) return Fail("unaligned bank load");
        const uint32_t end = lr.offset + count * 4u;
        if (end > bank_bytes) return Fail("bank load out of range");
        if (((lr.offset >> 2) & 3) + count > 4) return Fail("bank load crosses register");
        bank_max_end[ai.bank] = std::max(bank_max_end[ai.bank], end);
      }
      bank_used[ai.bank] = true;
      load_mask[i] = 1;
      load_rewrites[i] = lr;
    }
    std::vector<int64_t> bank2_off(mod.bound, -1);
    for (size_t i = 0; i < in_ops.size(); ++i) {
      if (!load_mask[i]) continue;
      const LoadRewrite& lr = load_rewrites[i];
      if (lr.bank == 2 && !lr.is_dyn && lr.res < bank2_off.size())
        bank2_off[lr.res] = int64_t(lr.offset);
    }

    // ---------------- Pass B: runtime descriptor arrays -> combined samplers -------
    std::vector<uint8_t> rta_kind(mod.bound, 0);
    std::vector<uint32_t> rta_elem(mod.bound, 0);
    for (uint32_t var = 1; var < mod.bound; ++var) {
      if (mod.var_storage[var] != 0) continue;  // UniformConstant only
      if (var >= mod.rtype.size()) continue;
      const uint32_t pty = mod.rtype[var];
      if (pty >= mod.types.size() || mod.types[pty].kind != TypeKind::kPointer ||
          mod.types[pty].f.size() < 2 || mod.types[pty].f[0] != 0)
        continue;
      const uint32_t pointee = mod.types[pty].f[1];
      if (pointee >= mod.types.size() || mod.types[pointee].kind != TypeKind::kRuntimeArray ||
          mod.types[pointee].f.empty())
        continue;
      const uint32_t elem = mod.types[pointee].f[0];
      if (elem >= mod.types.size()) continue;
      if (mod.types[elem].kind == TypeKind::kImage) { rta_kind[var] = 1; rta_elem[var] = elem; }
      else if (mod.types[elem].kind == TypeKind::kSampler) { rta_kind[var] = 2; rta_elem[var] = elem; }
    }
    std::vector<uint32_t> chain_var(mod.bound, 0), chain_index(mod.bound, 0);
    for (const Inst& inst : in_ops) {
      if ((inst.op == kOpAccessChain || inst.op == kOpInBoundsAccessChain) && inst.w.size() == 4) {
        const uint32_t var = inst.w[2];
        if (var < rta_kind.size() && rta_kind[var]) {
          chain_var[inst.w[1]] = var;
          chain_index[inst.w[1]] = inst.w[3];
        }
      }
    }
    std::vector<uint8_t> rt_load_valid(mod.bound, 0);
    std::vector<RtLoad> rt_loads(mod.bound);
    for (const Inst& inst : in_ops) {
      if (inst.op == kOpLoad && inst.w.size() >= 3 && inst.w[2] < chain_var.size() &&
          chain_var[inst.w[2]]) {
        const uint32_t var = chain_var[inst.w[2]];
        if (inst.w[0] != rta_elem[var]) return Fail("runtime array load type mismatch");
        RtLoad rl;
        rl.kind = rta_kind[var];
        rl.var = var;
        rl.index = chain_index[inst.w[2]];
        rl.elem = rta_elem[var];
        rt_load_valid[inst.w[1]] = 1;
        rt_loads[inst.w[1]] = rl;
      }
    }
    for (const Inst& inst : in_ops) {
      InstrRefs ir;
      if (!InstrInfo(inst.op, inst.w, ir)) continue;
      for (uint32_t ri : ir.refs) {
        if (ri >= inst.w.size()) continue;
        const uint32_t v = inst.w[ri];
        if (v < rt_load_valid.size() && rt_load_valid[v]) {
          if (inst.op == kOpSampledImage && (ri == 2 || ri == 3)) continue;
          if (inst.op == kOpImageQuerySizeLod && ri == 2 && rt_loads[v].kind == 1) continue;
          return Fail("runtime descriptor load has unexpected consumer");
        }
      }
    }
    auto ImageStage = [&](uint32_t elem, int64_t off, uint8_t& kind, uint8_t& stage) -> bool {
      if (elem >= mod.types.size() || mod.types[elem].kind != TypeKind::kImage ||
          mod.types[elem].f.size() < 2)
        return Fail("bad image type");
      const uint32_t dim = mod.types[elem].f[1];
      if (off >= 0 && off < 0x68 && (off % 4) == 0) {
        kind = 0;
        stage = uint8_t(off / 4);
        if (dim != 1) return Fail("2D descriptor offset with non-2D image");
        return true;
      }
      if (off >= 0x138 && off < 0x1a0 && (off % 4) == 0) {
        kind = 1;
        stage = uint8_t((off - 0x138) / 4);
        if (dim != 3) return Fail("cube descriptor offset with non-cube image");
        return true;
      }
      return Fail("image descriptor offset outside stage arrays");
    };
    uint32_t used_mask[2] = {0, 0};
    uint32_t sampled_ty_kind[2] = {0, 0};
    uint32_t kind_image_type[2] = {0, 0};
    for (size_t i = 0; i < in_ops.size(); ++i) {
      const Inst& inst = in_ops[i];
      if (inst.op == kOpSampledImage) {
        if (inst.w.size() < 4) return Fail("short OpSampledImage");
        const uint32_t res_ty = inst.w[0], res = inst.w[1], img = inst.w[2], smp = inst.w[3];
        if (img >= rt_load_valid.size() || smp >= rt_load_valid.size() || !rt_load_valid[img] ||
            !rt_load_valid[smp])
          return Fail("OpSampledImage operands are not runtime array loads");
        const RtLoad& il = rt_loads[img];
        const RtLoad& sl = rt_loads[smp];
        if (il.kind != 1 || sl.kind != 2) return Fail("OpSampledImage kind mismatch");
        if (il.index >= bank2_off.size() || sl.index >= bank2_off.size())
          return Fail("OpSampledImage index id");
        const int64_t ioff = bank2_off[il.index];
        const int64_t soff = bank2_off[sl.index];
        if (ioff < 0 || soff < 0) return Fail("sample index not from shared bank");
        uint8_t kind = 0, stage = 0;
        if (!ImageStage(il.elem, ioff, kind, stage)) return false;
        if (soff < 0x1a0 || soff >= 0x208 || (soff % 4) != 0)
          return Fail("sampler descriptor offset outside stage array");
        if (uint8_t((soff - 0x1a0) / 4) != stage) return Fail("image/sampler stage mismatch");
        if (sampled_ty_kind[kind] && sampled_ty_kind[kind] != res_ty)
          return Fail("inconsistent sampled image type");
        sampled_ty_kind[kind] = res_ty;
        if (kind_image_type[kind] && kind_image_type[kind] != il.elem)
          return Fail("inconsistent image type");
        kind_image_type[kind] = il.elem;
        used_mask[kind] |= 1u << stage;
        sample_mask[i] = 1;
        sample_rewrites[i] = {res_ty, res, kind, stage};
        if (res < mod.bound) {
          sampled_stage[res] = stage;
          sampled_kind[res] = kind;
        }
      } else if (inst.op == kOpImageQuerySizeLod) {
        if (inst.w.size() < 4) return Fail("short OpImageQuerySizeLod");
        const uint32_t img = inst.w[2];
        if (img >= rt_load_valid.size() || !rt_load_valid[img]) continue;
        const RtLoad& il = rt_loads[img];
        if (il.kind != 1) return Fail("query on sampler");
        if (il.index >= bank2_off.size()) return Fail("query index id");
        const int64_t ioff = bank2_off[il.index];
        if (ioff < 0) return Fail("query index not from shared bank");
        uint8_t kind = 0, stage = 0;
        if (!ImageStage(il.elem, ioff, kind, stage)) return false;
        if (kind != 0) return Fail("cube texture size query unsupported");
        const uint32_t rty = inst.w[0];
        if (rty >= mod.types.size() || mod.types[rty].kind != TypeKind::kVector ||
            mod.types[rty].f.size() < 2 || mod.types[rty].f[0] != uint_t || mod.types[rty].f[1] != 2)
          return Fail("unsupported texture size query result type");
        if (kind_image_type[kind] && kind_image_type[kind] != il.elem)
          return Fail("inconsistent image type");
        kind_image_type[kind] = il.elem;
        used_mask[kind] |= 1u << stage;
        query_mask[i] = 1;
        query_rewrites[i] = {rty, inst.w[1], inst.w[3], kind, stage};
      }
    }
    for (uint8_t stage = 0; stage < 26; ++stage) {
      if (used_mask[0] & (1u << stage)) {
        slot_2d[stage] = uint8_t(count_2d);
        info.stage_2d_slot[stage] = uint8_t(count_2d);
        info.stage_2d_unit[stage] = uint8_t(count_2d);
        ++count_2d;
      }
    }
    uint32_t cube_slot = 0;
    for (uint8_t stage = 0; stage < 26; ++stage) {
      if (used_mask[1] & (1u << stage)) {
        slot_cube[stage] = uint8_t(cube_slot);
        info.stage_cube_unit[stage] = uint8_t(count_2d + cube_slot);
        ++cube_slot;
      }
    }
    count_cube = cube_slot;
    info.tex_2d_count = uint8_t(count_2d);
    info.tex_cube_count = uint8_t(count_cube);
    info.tex_unit_count = uint8_t(count_2d + count_cube);

    // ---------------- preallocate globals ----------------
    zero_u = ConstUint(0);
    bool bank_dynamic[3] = {false, false, false};
    for (size_t i = 0; i < in_ops.size(); ++i) {
      if (!load_mask[i]) continue;
      const LoadRewrite& lr = load_rewrites[i];
      if (lr.is_dyn) {
        bank_dynamic[lr.bank] = true;
        const uint32_t ix_ty = mod.rtype[lr.dyn_index];
        const uint32_t regs = 256u;
        for (uint32_t v : {0u, regs - 1, regs}) {
          const uint64_t key = (uint64_t(ix_ty) << 32) | v;
          if (!int_consts.count(key)) int_consts[key] = ConstInt(ix_ty, v);
        }
      } else {
        const uint32_t reg = lr.offset >> 4;
        const uint64_t key = (uint64_t(uint_t) << 32) | reg;
        if (!reg_consts.count(key)) reg_consts[key] = ConstUint(reg);
      }
    }
    uint32_t bank_regs[3] = {0, 0, 0};
    for (int bank = 0; bank < 3; ++bank) {
      if (!bank_used[bank]) continue;
      uint32_t elem = 0;
      bool is_u = false;
      if (bank < 2) {
        for (uint32_t i = 0; i < mod.types.size(); ++i) {
          const TypeDesc& t = mod.types[i];
          if (t.kind == TypeKind::kVector && t.f.size() >= 2 && t.f[0] == float_t && t.f[1] == 4) {
            elem = i;
            break;
          }
        }
        if (!elem) elem = VecType(float_t, 4);
      } else {
        elem = VecType(uint_t, 4);
        is_u = true;
      }
      uint32_t regs = std::max(1u, (bank_max_end[bank] + 15u) / 16u);
      if (bank < 2 && bank_dynamic[bank]) regs = 256u;
      if (bank == 2) regs = std::min(regs, 80u);
      bank_regs[bank] = regs;
      const uint32_t len_c = ConstUint(regs);
      const uint32_t arr = ArrayType(elem, len_c);
      const uint32_t st = StructType(arr);
      const uint32_t sptr = PtrType(2, st);
      const uint32_t eptr = PtrType(2, elem);
      const uint32_t var = Alloc();
      bank_ubo[bank] = {elem, eptr, var, regs, is_u};
      new_decos.push_back(Inst{kOpDecorate, {arr, 6, 16}});
      new_decos.push_back(Inst{kOpMemberDecorate, {st, 0, 35, 0}});
      new_decos.push_back(Inst{kOpDecorate, {st, 2}});
      new_decos.push_back(Inst{kOpDecorate, {var, 34, 2}});
      new_decos.push_back(Inst{kOpDecorate, {var, 33, uint32_t(bank)}});
      var_defs.push_back(Inst{kOpVariable, {sptr, var, 2}});
    }
    for (int kind = 0; kind < 2; ++kind) {
      if (!used_mask[kind]) continue;
      const uint32_t count = kind == 0 ? count_2d : count_cube;
      uint32_t sampled_ty = sampled_ty_kind[kind];
      if (!sampled_ty) {
        const uint32_t img_tid = kind_image_type[kind];
        for (uint32_t i = 0; i < mod.types.size(); ++i) {
          const TypeDesc& t = mod.types[i];
          if (t.kind == TypeKind::kSampledImage && !t.f.empty() && t.f[0] == img_tid) {
            sampled_ty = i;
            break;
          }
        }
        if (!sampled_ty) {
          sampled_ty = Alloc();
          type_defs.push_back(Inst{kOpTypeSampledImage, {sampled_ty, img_tid}});
        }
        sampled_ty_kind[kind] = sampled_ty;
      }
      const uint32_t len_c = ConstUint(count);
      const uint32_t arr = ArrayType(sampled_ty, len_c);
      const uint32_t ptr = PtrType(0, arr);
      const uint32_t elem_ptr = PtrType(0, sampled_ty);
      const uint32_t var = Alloc();
      const uint32_t binding = kind == 0 ? 0u : count_2d;
      new_decos.push_back(Inst{kOpDecorate, {var, 34, 0}});
      new_decos.push_back(Inst{kOpDecorate, {var, 33, binding}});
      var_defs.push_back(Inst{kOpVariable, {ptr, var, 0}});
      CombinedArray ca;
      ca.arr = arr;
      ca.ptr = ptr;
      ca.var = var;
      ca.elem_ptr = elem_ptr;
      ca.sampled_ty = sampled_ty;
      ca.count = count;
      ca.stage_slot = kind == 0 ? slot_2d : slot_cube;
      combined[kind] = ca;
      has_combined[kind] = true;
    }
    const uint32_t total_slots = uint32_t(count_2d) + uint32_t(count_cube);
    bool any_query = false;
    for (size_t i = 0; i < in_ops.size(); ++i)
      if (query_mask[i]) any_query = true;
    if (total_slots) {
      // Texture unit information UBO: [0, total_slots) texture sizes,
      // [total_slots, 2 * total_slots) packed sampler result swizzles.
      const uint32_t elem = VecType(uint_t, 4);
      const uint32_t len_c = ConstUint(2u * total_slots);
      const uint32_t arr = ArrayType(elem, len_c);
      const uint32_t st = StructType(arr);
      const uint32_t sptr = PtrType(2, st);
      const uint32_t eptr = PtrType(2, elem);
      const uint32_t var = Alloc();
      size_ubo = {elem, eptr, var};
      has_size_ubo = true;
      new_decos.push_back(Inst{kOpDecorate, {arr, 6, 16}});
      new_decos.push_back(Inst{kOpMemberDecorate, {st, 0, 35, 0}});
      new_decos.push_back(Inst{kOpDecorate, {st, 2}});
      new_decos.push_back(Inst{kOpDecorate, {var, 34, 2}});
      new_decos.push_back(Inst{kOpDecorate, {var, 33, 3}});
      var_defs.push_back(Inst{kOpVariable, {sptr, var, 2}});
      for (uint32_t slot = 0; slot < 2u * total_slots; ++slot) ConstUint(slot);
    }
    if (total_slots) {
      // Constants used by the sampler result swizzle.
      for (uint32_t v : {3u, 4u, 5u, 6u, 7u, 9u}) ConstUint(v);
      ConstFloat(0.0f);
      ConstFloat(1.0f);
    }
    // Precreate cross-component shuffle vector types before the build pass.
    for (size_t i = 0; i < in_ops.size(); ++i) {
      if (!load_mask[i]) continue;
      const LoadRewrite& lr = load_rewrites[i];
      if (lr.is_dyn || lr.count <= 1) continue;
      const bool bank_u = lr.bank == 2;
      const bool same = (bank_u && lr.comp == 'u') || (!bank_u && lr.comp == 'f');
      if (!same) VecType(bank_u ? uint_t : float_t, lr.count);
    }

    // ---------------- build rewritten instruction stream ----------------
    std::vector<Inst> built;
    built.reserve(in_ops.size() + in_ops.size() / 4 + 64);
    bool decos_inserted = false, globals_inserted = false;
    auto is_global_start = [](uint16_t op) {
      return (op >= kOpTypeVoid && op <= kOpTypeFunction) || (op >= kOpConstantTrue && op <= 53);
    };
    for (size_t i = 0; i < in_ops.size(); ++i) {
      const Inst& inst = in_ops[i];
      if (!decos_inserted && is_global_start(inst.op) && inst.op != kOpDecorate &&
          inst.op != kOpMemberDecorate) {
        for (const Inst& d : new_decos) built.push_back(d);
        decos_inserted = true;
      }
      if (inst.op == kOpFunction && !globals_inserted) {
        for (const Inst& g : const_defs) built.push_back(g);
        for (const Inst& g : type_defs) built.push_back(g);
        for (const Inst& g : var_defs) built.push_back(g);
        globals_inserted = true;
      }
      if (load_mask[i]) {
        const LoadRewrite& lr = load_rewrites[i];
        const BankUbo& bu = bank_ubo[lr.bank];
        const bool elem_is_u = bu.is_u;
        if (lr.is_dyn) {
          const uint32_t ix_ty = mod.rtype[lr.dyn_index];
          const uint32_t c0 = int_consts[(uint64_t(ix_ty) << 32) | 0];
          const uint32_t cx = int_consts[(uint64_t(ix_ty) << 32) | (bu.regs - 1)];
          const uint32_t cl = int_consts[(uint64_t(ix_ty) << 32) | bu.regs];
          const uint32_t c1 = Alloc(), cl1 = Alloc(), c2 = Alloc(), cl2 = Alloc(), p = Alloc();
          built.push_back(Inst{kOpSLessThan, {bool_t, c1, lr.dyn_index, c0}});
          built.push_back(Inst{kOpSelect, {ix_ty, cl1, c1, c0, lr.dyn_index}});
          built.push_back(Inst{kOpSLessThan, {bool_t, c2, cl1, cl}});
          built.push_back(Inst{kOpSelect, {ix_ty, cl2, c2, cl1, cx}});
          built.push_back(Inst{kOpAccessChain, {bu.eptr, p, bu.var, zero_u, cl2}});
          built.push_back(Inst{kOpLoad, {lr.rty, lr.res, p}});
        } else {
          const uint32_t reg = lr.offset >> 4;
          const uint32_t comp = (lr.offset >> 2) & 3;
          const uint32_t reg_c = reg_consts[(uint64_t(uint_t) << 32) | reg];
          const bool res_is_u = lr.comp == 'u';
          const bool res_is_f = lr.comp == 'f';
          const bool same = (elem_is_u && res_is_u) || (!elem_is_u && res_is_f);
          if (lr.count == 4 && comp == 0 && same && lr.rty == bu.elem) {
            const uint32_t p = Alloc();
            built.push_back(Inst{kOpAccessChain, {bu.eptr, p, bu.var, zero_u, reg_c}});
            built.push_back(Inst{kOpLoad, {lr.rty, lr.res, p}});
          } else {
            const uint32_t p = Alloc(), regs = Alloc();
            built.push_back(Inst{kOpAccessChain, {bu.eptr, p, bu.var, zero_u, reg_c}});
            built.push_back(Inst{kOpLoad, {bu.elem, regs, p}});
            if (lr.count == 1) {
              if (same) {
                built.push_back(Inst{kOpCompositeExtract, {lr.rty, lr.res, regs, comp}});
              } else if (elem_is_u && res_is_f) {
                const uint32_t tmp = Alloc();
                built.push_back(Inst{kOpCompositeExtract, {uint_t, tmp, regs, comp}});
                built.push_back(Inst{kOpBitcast, {lr.rty, lr.res, tmp}});
              } else if (!elem_is_u && res_is_u) {
                const uint32_t tmp = Alloc();
                built.push_back(Inst{kOpCompositeExtract, {float_t, tmp, regs, comp}});
                built.push_back(Inst{kOpBitcast, {lr.rty, lr.res, tmp}});
              } else {
                return Fail("unsupported scalar bank load conversion");
              }
            } else {
              if (same) {
                std::vector<uint32_t> w = {lr.rty, lr.res, regs, regs};
                for (uint32_t k = 0; k < lr.count; ++k) w.push_back(comp + k);
                built.push_back(Inst{kOpVectorShuffle, std::move(w)});
              } else {
                const uint32_t st = VecType(elem_is_u ? uint_t : float_t, lr.count);
                const uint32_t tmp = Alloc();
                std::vector<uint32_t> w = {st, tmp, regs, regs};
                for (uint32_t k = 0; k < lr.count; ++k) w.push_back(comp + k);
                built.push_back(Inst{kOpVectorShuffle, std::move(w)});
                built.push_back(Inst{kOpBitcast, {lr.rty, lr.res, tmp}});
              }
            }
          }
        }
      } else if (sample_mask[i]) {
        const SampleRewrite& sr = sample_rewrites[i];
        const CombinedArray& ca = combined[sr.kind];
        const uint32_t slot = ca.stage_slot[sr.stage];
        const uint32_t slot_c = ExistingConst(uint_t, slot);
        if (!slot_c) return Fail("missing slot constant");
        const uint32_t p = Alloc();
        built.push_back(Inst{kOpAccessChain, {ca.elem_ptr, p, ca.var, slot_c}});
        built.push_back(Inst{kOpLoad, {sr.res_ty, sr.res, p}});
      } else if (query_mask[i]) {
        const QueryRewrite& qr = query_rewrites[i];
        if (!has_size_ubo) return Fail("missing size UBO");
        const uint32_t slot = slot_2d[qr.stage];
        const uint32_t slot_c = ExistingConst(uint_t, slot);
        if (!slot_c) return Fail("missing size slot constant");
        const uint32_t p = Alloc(), regs = Alloc();
        built.push_back(Inst{kOpAccessChain, {size_ubo.eptr, p, size_ubo.var, zero_u, slot_c}});
        built.push_back(Inst{kOpLoad, {size_ubo.elem, regs, p}});
        built.push_back(Inst{kOpVectorShuffle, {qr.rty, qr.res, regs, regs, 0, 1}});
      } else if ((inst.op == kOpImageSampleImplicitLod ||
                  inst.op == kOpImageSampleExplicitLod) &&
                 inst.w.size() >= 4 && inst.w[2] < sampled_stage.size() &&
                 sampled_stage[inst.w[2]] != 0xFF && has_size_ubo) {
        const uint32_t rty = inst.w[0];
        const uint8_t st = sampled_stage[inst.w[2]];
        const uint8_t kind = sampled_kind[inst.w[2]];
        const uint8_t slot = kind == 0 ? slot_2d[st] : slot_cube[st];
        if (rty >= mod.types.size() || mod.types[rty].kind != TypeKind::kVector ||
            mod.types[rty].f.size() < 2 || mod.types[rty].f[0] != float_t ||
            mod.types[rty].f[1] != 4 || st >= 26 || slot == 0xFF) {
          built.push_back(inst);
        } else {
          const uint32_t total_slots = uint32_t(count_2d) + uint32_t(count_cube);
          const uint32_t global_slot =
              kind == 0 ? uint32_t(slot) : uint32_t(count_2d) + uint32_t(slot);
          const uint32_t swz_c = ExistingConst(uint_t, total_slots + global_slot);
          const uint32_t c3 = ExistingConst(uint_t, 3);
          const uint32_t c4 = ExistingConst(uint_t, 4);
          const uint32_t c5 = ExistingConst(uint_t, 5);
          const uint32_t c7 = ExistingConst(uint_t, 7);
          const uint32_t f0 = ExistingConst(float_t, 0);
          const uint32_t f1 = ExistingConst(float_t, 0x3F800000u);
          if (!swz_c || !c3 || !c4 || !c5 || !c7 || !f0 || !f1) {
            return Fail("missing swizzle constants");
          }
          const uint32_t p = Alloc(), pv = Alloc(), pack = Alloc();
          built.push_back(Inst{kOpAccessChain, {size_ubo.eptr, p, size_ubo.var, zero_u, swz_c}});
          built.push_back(Inst{kOpLoad, {size_ubo.elem, pv, p}});
          built.push_back(Inst{kOpCompositeExtract, {uint_t, pack, pv, 0}});
          const uint32_t raw = Alloc();
          Inst raw_inst = inst;
          raw_inst.w[1] = raw;
          built.push_back(std::move(raw_inst));
          uint32_t comps[4] = {0, 0, 0, 0};
          for (uint32_t k = 0; k < 4; ++k) {
            uint32_t src_pack = pack;
            if (k) {
              const uint32_t shc = ExistingConst(uint_t, k * 3u);
              if (!shc) return Fail("missing shift constant");
              const uint32_t sh = Alloc();
              built.push_back(Inst{kOpShiftRightLogical, {uint_t, sh, pack, shc}});
              src_pack = sh;
            }
            const uint32_t idx = Alloc();
            built.push_back(Inst{kOpBitwiseAnd, {uint_t, idx, src_pack, c7}});
            const uint32_t in_range = Alloc();
            built.push_back(Inst{kOpULessThan, {bool_t, in_range, idx, c4}});
            const uint32_t extracted = Alloc();
            built.push_back(Inst{kOpVectorExtractDynamic, {float_t, extracted, raw, idx}});
            const uint32_t is_one = Alloc();
            built.push_back(Inst{kOpIEqual, {bool_t, is_one, idx, c5}});
            const uint32_t one_or_zero = Alloc();
            built.push_back(Inst{kOpSelect, {float_t, one_or_zero, is_one, f1, f0}});
            const uint32_t channel = Alloc();
            built.push_back(
                Inst{kOpSelect, {float_t, channel, in_range, extracted, one_or_zero}});
            comps[k] = channel;
          }
          built.push_back(Inst{kOpCompositeConstruct,
                               {rty, inst.w[1], comps[0], comps[1], comps[2], comps[3]}});
        }
      } else if (inst.op == kOpMemoryModel) {
        built.push_back(Inst{kOpMemoryModel, {0, 1}});
      } else {
        built.push_back(inst);
      }
    }
    if (!decos_inserted || !globals_inserted) return Fail("global insertion point not found");
    out_ops = std::move(built);

    // Fill metadata.
    info.ubo_bank_mask = 0;
    for (int bank = 0; bank < 3; ++bank) {
      if (bank_used[bank]) {
        info.ubo_bank_mask |= uint8_t(1u << bank);
        info.bank_used_bytes[bank] = bank_regs[bank] * 16u;
      } else {
        info.bank_used_bytes[bank] = 0;
      }
    }
    if (has_size_ubo) {
      info.ubo_bank_mask |= 1u << 3;
      info.size_ubo_bytes = uint32_t(count_2d + count_cube) * 2u * 16u;
      info.uses_texture_size_2d = any_query;
    } else {
      info.size_ubo_bytes = 0;
      info.uses_texture_size_2d = false;
    }
    return true;
  }
};

std::vector<Inst> Dce(const std::vector<Inst>& ops, uint32_t bound) {
  const size_t n = ops.size();
  std::vector<InstrRefs> infos(n);
  std::vector<int32_t> def_index(bound, -1);
  for (size_t i = 0; i < n; ++i) {
    InstrInfo(ops[i].op, ops[i].w, infos[i]);
    if (infos[i].def && infos[i].def < bound) def_index[infos[i].def] = int32_t(i);
  }
  std::vector<uint8_t> live(bound, 0);
  std::vector<uint32_t> work;
  auto mark = [&](uint32_t id) {
    if (id < bound && !live[id]) {
      live[id] = 1;
      work.push_back(id);
    }
  };
  for (size_t i = 0; i < n; ++i) {
    if (infos[i].marker) continue;
    const Inst& inst = ops[i];
    if (inst.op == kOpFunctionCall && infos[i].def) mark(infos[i].def);
    if (infos[i].def == 0 || inst.op == kOpFunctionParameter || inst.op == kOpLabel) {
      for (uint32_t ri : infos[i].refs)
        if (ri < inst.w.size()) mark(inst.w[ri]);
    }
  }
  while (!work.empty()) {
    const uint32_t x = work.back();
    work.pop_back();
    const int32_t di = def_index[x];
    if (di < 0) continue;
    if (infos[di].marker) continue;
    const Inst& inst = ops[di];
    for (uint32_t ri : infos[di].refs)
      if (ri < inst.w.size()) mark(inst.w[ri]);
  }
  std::vector<Inst> out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const Inst& inst = ops[i];
    const uint32_t rid = infos[i].def;
    if (infos[i].marker == 1 || infos[i].marker == 2) {
      if (!inst.w.empty() && inst.w[0] < bound && live[inst.w[0]] && def_index[inst.w[0]] >= 0)
        out.push_back(inst);
      continue;
    }
    if (rid && inst.op != kOpFunction && inst.op != kOpFunctionParameter &&
        inst.op != kOpLabel && !live[rid])
      continue;
    out.push_back(inst);
  }
  return out;
}

bool Lower64(const Module& mod, const std::vector<Inst>& ops, uint32_t& bound,
             std::vector<Inst>& out, std::string& error) {
  std::vector<uint8_t> i64_type(mod.bound, 0);
  for (uint32_t i = 0; i < mod.types.size(); ++i) {
    const TypeDesc& t = mod.types[i];
    if (t.kind == TypeKind::kInt && !t.f.empty() && t.f[0] == 64) i64_type[i] = 1;
  }
  bool any64 = false;
  for (uint8_t v : i64_type) any64 = any64 || v != 0;
  if (!any64) {
    out = ops;
    return true;
  }

  uint32_t uint_t = 0, bool_t = 0;
  for (uint32_t i = 0; i < mod.types.size(); ++i) {
    const TypeDesc& t = mod.types[i];
    if (t.kind == TypeKind::kInt && t.f.size() >= 2 && t.f[0] == 32 && t.f[1] == 0 && !uint_t)
      uint_t = i;
    if (t.kind == TypeKind::kBool && !bool_t) bool_t = i;
  }
  if (!uint_t || !bool_t) {
    error = "lower64: missing uint/bool type";
    return false;
  }
  std::vector<uint8_t> is_val64(mod.bound, 0);
  std::unordered_map<uint32_t, uint64_t> const64;
  for (const Inst& inst : ops) {
    InstrRefs ir;
    if (!InstrInfo(inst.op, inst.w, ir)) continue;
    const uint32_t rid = ir.def;
    if (!rid || rid >= mod.bound) continue;
    const uint32_t rty = mod.rtype[rid];
    if (rty < i64_type.size() && i64_type[rty]) {
      is_val64[rid] = 1;
      if (inst.op == kOpConstant) const64[rid] = mod.const_val[rid];
      if (inst.op != kOpConstant && inst.op != kOpUConvert && inst.op != kOpBitwiseAnd &&
          inst.op != kOpShiftLeftLogical) {
        error = "lower64: unsupported 64-bit instruction";
        return false;
      }
    }
  }
  for (const Inst& inst : ops) {
    if (inst.op == kOpConstant) continue;
    InstrRefs ir;
    if (!InstrInfo(inst.op, inst.w, ir)) continue;
    for (uint32_t ri : ir.refs) {
      if (ri >= inst.w.size()) continue;
      const uint32_t v = inst.w[ri];
      if (v < is_val64.size() && is_val64[v]) {
        if (inst.op != kOpBitwiseAnd && inst.op != kOpShiftLeftLogical &&
            inst.op != kOpINotEqual) {
          error = "lower64: unsupported 64-bit operand consumer";
          return false;
        }
      }
    }
  }
  std::set<uint32_t> needed = {0, 1, 31, 32, 63};
  for (auto& [id, val] : const64) {
    needed.insert(uint32_t(val & 0xFFFFFFFFu));
    needed.insert(uint32_t((val >> 32) & 0xFFFFFFFFu));
  }
  uint32_t nb = mod.bound;
  std::unordered_map<uint32_t, uint32_t> cid;
  std::vector<Inst> const_defs;
  for (uint32_t val : needed) {
    const uint32_t id = nb++;
    cid[val] = id;
    const_defs.push_back(Inst{kOpConstant, {uint_t, id, val}});
  }
  const uint32_t zero = cid[0], one = cid[1], c31 = cid[31], c32 = cid[32], c63 = cid[63];
  const size_t cap = size_t(mod.bound) + ops.size() * 16 + 1024;
  std::vector<uint32_t> lo(cap, 0), hi(cap, 0);
  std::vector<uint8_t> hz(cap, 0);
  auto ensure = [&](uint32_t id) {
    if (id >= lo.size()) {
      lo.resize(id + 1024);
      hi.resize(id + 1024);
      hz.resize(id + 1024);
    }
  };
  for (auto& [id, val] : const64) {
    ensure(id);
    lo[id] = cid[uint32_t(val & 0xFFFFFFFFu)];
    hi[id] = cid[uint32_t((val >> 32) & 0xFFFFFFFFu)];
    hz[id] = (hi[id] == zero) ? 1 : 0;
  }
  auto resolve = [&](uint32_t v, uint32_t& l, uint32_t& h, uint8_t& z) -> bool {
    if (v < lo.size() && lo[v] != 0) {
      l = lo[v];
      h = hi[v];
      z = hz[v];
      return true;
    }
    return false;
  };
  out.clear();
  out.reserve(ops.size() * 2 + 64);
  bool inserted = false;
  for (const Inst& inst : ops) {
    if (inst.op == kOpFunction && !inserted) {
      for (const Inst& c : const_defs) out.push_back(c);
      inserted = true;
    }
    InstrRefs ir;
    InstrInfo(inst.op, inst.w, ir);
    const uint32_t rid = ir.def;
    const bool rid64 = rid && rid < is_val64.size() && is_val64[rid];
    if (inst.op == kOpConstant && rid64) continue;
    if (inst.op == kOpUConvert && rid64) {
      ensure(rid);
      lo[rid] = inst.w[2];
      hi[rid] = zero;
      hz[rid] = 1;
      continue;
    }
    if (inst.op == kOpBitwiseAnd && rid64) {
      uint32_t l1, h1, l2, h2;
      uint8_t z1, z2;
      if (!resolve(inst.w[2], l1, h1, z1) || !resolve(inst.w[3], l2, h2, z2)) {
        error = "lower64: unresolved operand";
        return false;
      }
      const uint32_t nl = nb++;
      ensure(nl);
      out.push_back(Inst{kOpBitwiseAnd, {uint_t, nl, l1, l2}});
      ensure(rid);
      lo[rid] = nl;
      if (z1 || z2) {
        hi[rid] = zero;
        hz[rid] = 1;
      } else {
        const uint32_t nh = nb++;
        ensure(nh);
        out.push_back(Inst{kOpBitwiseAnd, {uint_t, nh, h1, h2}});
        hi[rid] = nh;
        hz[rid] = 0;
      }
      continue;
    }
    if (inst.op == kOpShiftLeftLogical && rid64) {
      const uint32_t base = inst.w[2];
      auto bc = const64.find(base);
      if (bc == const64.end() || bc->second != 1) {
        error = "lower64: unsupported shift base";
        return false;
      }
      uint32_t alo, ahi;
      uint8_t az;
      if (!resolve(inst.w[3], alo, ahi, az)) {
        error = "lower64: unresolved shift amount";
        return false;
      }
      const uint32_t s1 = nb++, s2 = nb++, cond = nb++, shifted = nb++, nlo = nb++, nhi = nb++;
      ensure(nhi);
      out.push_back(Inst{kOpBitwiseAnd, {uint_t, s1, alo, c63}});
      out.push_back(Inst{kOpBitwiseAnd, {uint_t, s2, s1, c31}});
      out.push_back(Inst{kOpULessThan, {bool_t, cond, s1, c32}});
      out.push_back(Inst{kOpShiftLeftLogical, {uint_t, shifted, one, s2}});
      out.push_back(Inst{kOpSelect, {uint_t, nlo, cond, shifted, zero}});
      out.push_back(Inst{kOpSelect, {uint_t, nhi, cond, zero, shifted}});
      ensure(rid);
      lo[rid] = nlo;
      hi[rid] = nhi;
      hz[rid] = 0;
      continue;
    }
    if (inst.op == kOpINotEqual && inst.w.size() >= 4 &&
        ((inst.w[2] < is_val64.size() && is_val64[inst.w[2]]) ||
         (inst.w[3] < is_val64.size() && is_val64[inst.w[3]]))) {
      const uint32_t a2 = inst.w[2], a3 = inst.w[3];
      const bool c2 = const64.count(a2) != 0, c3 = const64.count(a3) != 0;
      uint32_t other = 0, const_side = 0;
      if (c2) { const_side = a2; other = a3; }
      else if (c3) { const_side = a3; other = a2; }
      else {
        error = "lower64: INotEqual without constant";
        return false;
      }
      if (const64[const_side] != 0) {
        error = "lower64: INotEqual against nonzero constant";
        return false;
      }
      uint32_t l, h;
      uint8_t z;
      if (!resolve(other, l, h, z)) {
        error = "lower64: unresolved INotEqual operand";
        return false;
      }
      if (z) {
        out.push_back(Inst{kOpINotEqual, {inst.w[0], inst.w[1], l, zero}});
      } else {
        const uint32_t t1 = nb++, t2 = nb++;
        ensure(t2);
        out.push_back(Inst{kOpINotEqual, {inst.w[0], t1, l, zero}});
        out.push_back(Inst{kOpINotEqual, {inst.w[0], t2, h, zero}});
        out.push_back(Inst{kOpLogicalOr, {inst.w[0], inst.w[1], t1, t2}});
      }
      continue;
    }
    // Validate no leftover 64-bit values.
    if (rid64) {
      error = "lower64: leftover 64-bit definition";
      return false;
    }
    for (uint32_t ri : ir.refs) {
      if (ri >= inst.w.size()) continue;
      const uint32_t v = inst.w[ri];
      if (v < is_val64.size() && is_val64[v]) {
        error = "lower64: leftover 64-bit use";
        return false;
      }
    }
    out.push_back(inst);
  }
  if (!inserted) {
    error = "lower64: no function";
    return false;
  }
  bound = nb;
  return true;
}

std::vector<Inst> CleanupCaps(const std::vector<Inst>& ops) {
  bool has_int64 = false;
  for (const Inst& inst : ops) {
    if (inst.op == kOpTypeInt && inst.w.size() >= 2 && inst.w[1] == 64) has_int64 = true;
  }
  std::vector<Inst> out;
  out.reserve(ops.size());
  for (const Inst& inst : ops) {
    if (inst.op == kOpCapability && inst.w.size() >= 1) {
      const uint32_t cap = inst.w[0];
      if (cap == 5347 || cap == 5302) continue;
      if (cap == 11 && !has_int64) continue;
    }
    if (inst.op == kOpExtension) {
      std::string s;
      bool done = false;
      for (uint32_t v : inst.w) {
        for (int b = 0; b < 4; ++b) {
          const char c = char((v >> (b * 8)) & 0xFF);
          if (c == 0) { done = true; break; }
          s.push_back(c);
        }
        if (done) break;
      }
      if (s == "SPV_KHR_physical_storage_buffer" || s == "SPV_EXT_descriptor_indexing" ||
          s == "SPV_KHR_storage_buffer_storage_class")
        continue;
    }
    out.push_back(inst);
  }
  return out;
}

}  // namespace

bool RewriteSpirvForDeko3D(std::span<const uint32_t> in, std::vector<uint32_t>& out,
                           SpirvRewriteInfo& info, std::string* error) {
  info = {};
  info.stage_2d_slot.fill(0xFF);
  info.stage_cube_unit.fill(0xFF);
  info.stage_2d_unit.fill(0xFF);
  if (in.size() < 5 || in[0] != kSpirvMagic) {
    if (error) *error = "invalid SPIR-V magic";
    return false;
  }
  const uint32_t orig_bound = in[3];
  if (orig_bound == 0 || orig_bound > 4u * 1024u * 1024u) {
    if (error) *error = "invalid SPIR-V bound";
    return false;
  }
  uint32_t hdr[5];
  for (int i = 0; i < 5; ++i) hdr[i] = in[i];
  std::vector<Inst> ops;
  if (!ParseModule(in, hdr, ops)) {
    if (error) *error = "malformed SPIR-V instruction stream";
    return false;
  }
  Module mod;
  mod.Build(ops, orig_bound);
  Rewriter rw;
  std::vector<Inst> rewritten;
  if (!rw.Run(mod, ops, rewritten, info)) {
    if (error) *error = rw.error.empty() ? "rewrite failed" : rw.error;
    return false;
  }
  uint32_t bound1 = rw.bound;
  std::vector<Inst> ops1 = Dce(rewritten, bound1);
  Module mod1;
  mod1.Build(ops1, bound1);
  std::vector<Inst> ops2;
  uint32_t bound2 = bound1;
  std::string e2;
  if (!Lower64(mod1, ops1, bound2, ops2, e2)) {
    if (error) *error = e2;
    return false;
  }
  std::vector<Inst> ops3 = Dce(ops2, bound2);
  std::vector<Inst> ops4 = CleanupCaps(ops3);
  out.clear();
  out.reserve(in.size() / 2 + 64);
  for (int i = 0; i < 5; ++i) out.push_back(hdr[i]);
  out[3] = bound2;
  for (const Inst& inst : ops4) {
    out.push_back((uint32_t(inst.w.size() + 1) << 16) | inst.op);
    out.insert(out.end(), inst.w.begin(), inst.w.end());
  }
  return true;
}

}  // namespace gta4::deko3d
