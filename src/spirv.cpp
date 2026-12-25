#include "spirv.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>

namespace {

constexpr uint32_t kMagic = 0x07230203;
constexpr size_t kHeader = 5, kBoundWord = 3;

enum Op : uint32_t {
    kName = 5, kExtInst = 12, kEntryPoint = 15, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23, kTypeImage = 25, kTypeSampledImage = 27,
    kTypePointer = 32, kConstant = 43, kConstantComposite = 44, kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kMemberDecorate = 72, kVectorShuffle = 79, kCompositeConstruct = 80, kCompositeExtract = 81,
    kCompositeInsert = 82, kCopyObject = 83, kSampleImplicit = 87, kSampleExplicit = 88, kImageFetch = 95, kGather = 96, kFNegate = 127, kFAdd = 129, kFSub = 131,
    kFMul = 133, kFDiv = 136, kVectorTimesScalar = 142, kDot = 148, kSelect = 169, kFOrdEqual = 180, kFOrdLessThan = 184, kFUnordGreaterEqual = 191, kPhi = 245,
    kLoopMerge = 246, kSelectionMerge = 247, kLabel = 248, kBranch = 249, kBranchConditional = 250, kKill = 252, kUnreachable = 255,
};
enum Ext : uint32_t {
    kFAbs = 4, kFSign = 6, kFloor = 8, kFract = 10, kSin = 13, kCos = 14, kPow = 26, kExp = 27, kLog = 28, kExp2 = 29, kLog2 = 30, kSqrt = 31,
    kInverseSqrt = 32, kFMin = 37, kFMax = 40, kFClamp = 43, kFMix = 46, kStep = 48, kSmoothStep = 49, kFma = 50, kLength = 66, kCross = 68, kNormalize = 69,
    kReflect = 71, kNMin = 79, kNMax = 80, kNClamp = 81,
};
constexpr uint32_t kFragment = 4, kLodOperand = 2, kRelaxedPrecision = 0, kBinding = 33, kDescriptorSet = 34, kCube = 3;
constexpr uint32_t kUniformConstant = 0, kInput = 1, kUniform = 2, kPrivate = 6, kFunctionStorage = 7, kPushConstant = 9;

struct Instruction {
    uint32_t op, count;
    const uint32_t* w;  // w[0] is the opcode
};

struct Shader {
    std::vector<Instruction> all;
    std::vector<const uint32_t*> of;  // where an id is made
    size_t types = 0;                 // word where the first function starts
    size_t decorations = 0;           // word after the last decoration or name
    size_t body = 0;                  // index of the first function in `all`
    uint32_t bound = 0;

    uint32_t OpOf(uint32_t id) const { return id < bound && of[id] ? *of[id] & 0xffff : 0; }
    const uint32_t* Def(uint32_t id, uint32_t op) const { return OpOf(id) == op ? of[id] : nullptr; }
};

bool NoResult(uint32_t op) {
    return op == 0 || op == 8 || op == 317 || op == kFunctionEnd || op == kStore || op == 63 || op == 99 || op == kLoopMerge || op == kSelectionMerge || (op >= 249 && op <= kUnreachable) ||
           (op >= 218 && op <= 225);
}

bool Parse(const Words& code, Shader& s) {
    if (code.size() < kHeader || code[0] != kMagic) return false;
    s.bound = code[kBoundWord];
    if (s.bound > 1 << 20) return false;
    s.of.assign(s.bound, nullptr);
    bool fragment = false;
    for (size_t i = kHeader; i < code.size();) {
        const uint32_t* w = &code[i];
        const uint32_t op = *w & 0xffff, count = *w >> 16;
        if (!count || i + count > code.size()) return false;
        if (op == kEntryPoint) fragment = w[1] == kFragment;
        if (op == kFunction && !s.types) s.types = i, s.body = s.all.size();
        if (op == kName || op == 6 || (op >= kDecorate && op <= 74)) s.decorations = i + count;
        uint32_t id = 0;
        if (s.types) id = NoResult(op) ? 0 : op == kLabel ? w[1] : count > 2 ? w[2] : 0;
        else if (op >= 19 && op <= 39) id = w[1];
        else if (op == 11) id = w[1];
        else if ((op >= 41 && op <= 52) || op == kVariable || op == 1) id = w[2];
        if (id) {
            if (id >= s.bound) return false;
            s.of[id] = w;
        }
        s.all.push_back({op, count, w});
        i += count;
    }
    return fragment && s.types && s.decorations;
}

void Emit(Words& out, uint32_t op, std::initializer_list<uint32_t> operands) {
    out.push_back((operands.size() + 1) << 16 | op);
    out.insert(out.end(), operands);
}

float Float(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
uint32_t Bits(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return bits;
}

bool Vec2(const Shader& s, uint32_t id, float (&out)[2]) {
    const uint32_t* c = s.Def(id, kConstantComposite);
    if (!c || *c >> 16 != 5) return false;
    for (int i = 0; i < 2; ++i) {
        const uint32_t* f = s.Def(c[3 + i], kConstant);
        if (!f || s.OpOf(f[1]) != kTypeFloat) return false;
        out[i] = Float(f[3]);
    }
    return true;
}

}  // namespace

bool GatherShadows(Words& code) {
    Shader s;
    if (!Parse(code, s)) return false;

    // One read of the filter: texture at (corner + step) * texel, where corner is a local variable.
    struct Read { size_t at; const uint32_t* w; uint32_t texture, corner, value, size; float step[2]; };
    std::vector<Read> reads;
    size_t block = 0;
    std::vector<size_t> blocks;
    for (size_t i = s.body; i < s.all.size(); ++i) {
        const Instruction& in = s.all[i];
        if (in.op == kLabel) block = i;
        if (in.op != kSampleExplicit || in.count != 7 || in.w[5] != kLodOperand) continue;
        const uint32_t* lod = s.Def(in.w[6], kConstant);
        const uint32_t* image = s.Def(in.w[3], kLoad);
        const uint32_t* where = s.Def(in.w[4], kFMul);
        if (!lod || lod[3] != 0 || !image || !where) continue;
        Read r{i, in.w, image[3], 0, where[3], where[4], {0, 0}};
        const uint32_t* corner = s.Def(where[3], kLoad);
        if (const uint32_t* sum = s.Def(where[3], kFAdd)) {
            corner = s.Def(sum[3], kLoad);
            if (!Vec2(s, sum[4], r.step)) continue;
        }
        if (!corner) continue;
        r.corner = corner[3];
        r.value = corner[2];
        reads.push_back(r);
        blocks.push_back(block);
    }

    const uint32_t* zero = nullptr;
    for (size_t i = 0; i < s.body; ++i) {
        const uint32_t* w = s.all[i].w;
        if (s.all[i].op == kConstant && s.OpOf(w[1]) == kTypeInt && s.of[w[1]][2] == 32 && w[3] == 0) zero = w;
    }
    if (!zero) return false;

    struct Edit { Words before, instead; };
    std::map<size_t, Edit> edits;
    Words constants;
    uint32_t next = s.bound;
    for (size_t k = 0; k + 9 <= reads.size();) {
        const Read* r = &reads[k];
        bool same = true;
        for (int i = 1; i < 9; ++i) same &= r[i].texture == r->texture && r[i].corner == r->corner && blocks[k + i] == blocks[k];
        // The corner is stored once, as floor(...) + half a texel.
        const uint32_t* sum = nullptr;
        int stores = 0;
        for (size_t i = s.body; same && i < s.all.size(); ++i)
            if (s.all[i].op == kStore && s.all[i].w[1] == r->corner) ++stores, sum = s.Def(s.all[i].w[2], kFAdd);
        const uint32_t* floor = sum ? s.Def(sum[3], kExtInst) : nullptr;
        float base[2];
        same = same && stores == 1 && floor && floor[4] == kFloor && Vec2(s, sum[4], base);
        // Every read hits the middle of a texel, and together they are all of 3x3.
        int texel[9][2], low[2] = {1000, 1000};
        for (int i = 0; same && i < 9; ++i)
            for (int a = 0; a < 2; ++a) {
                const float at = base[a] + r[i].step[a];
                texel[i][a] = std::floor(at);
                same &= at - texel[i][a] == 0.5f;
                low[a] = std::min(low[a], texel[i][a]);
            }
        int seen = 0;
        for (int i = 0; same && i < 9; ++i) {
            const int x = texel[i][0] - low[0], y = texel[i][1] - low[1];
            if (x > 2 || y > 2) same = false;
            else seen |= 1 << (y * 3 + x);
        }
        if (!same || seen != 0x1ff) {
            ++k;
            continue;
        }
        const uint32_t vec4 = r->w[1], vec2 = s.of[r->w[4]][1], scalar = s.of[vec2][2];
        Words& before = edits[r->at].before;
        uint32_t gather[2][2];
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x) {
                const uint32_t cx = next++, cy = next++, step = next++, moved = next++, where = next++;
                gather[y][x] = next++;
                // The point where the four texels meet, seen from the corner.
                Emit(constants, kConstant, {scalar, cx, Bits(low[0] + x + 1 - base[0])});
                Emit(constants, kConstant, {scalar, cy, Bits(low[1] + y + 1 - base[1])});
                Emit(constants, kConstantComposite, {vec2, step, cx, cy});
                Emit(before, kFAdd, {vec2, moved, r->value, step});
                Emit(before, kFMul, {vec2, where, moved, r->size});
                Emit(before, kGather, {vec4, gather[y][x], r->w[3], where, zero[2]});
            }
        for (int i = 0; i < 9; ++i) {
            const int x = texel[i][0] - low[0], y = texel[i][1] - low[1];
            const int gx = x == 2, gy = y == 2, right = x - gx, down = y - gy;
            const uint32_t part = down ? (right ? 1 : 0) : (right ? 2 : 3);
            const uint32_t g = gather[gy][gx];
            Emit(edits[r[i].at].instead, kVectorShuffle, {vec4, r[i].w[2], g, g, part, part, part, part});
        }
        k += 9;
    }
    if (edits.empty()) return false;

    Words out(code.begin(), code.begin() + s.types);
    out.insert(out.end(), constants.begin(), constants.end());
    for (size_t i = s.body; i < s.all.size(); ++i) {
        const auto e = edits.find(i);
        if (e == edits.end()) {
            out.insert(out.end(), s.all[i].w, s.all[i].w + s.all[i].count);
        } else {
            out.insert(out.end(), e->second.before.begin(), e->second.before.end());
            out.insert(out.end(), e->second.instead.begin(), e->second.instead.end());
        }
    }
    out[kBoundWord] = next;
    code.swap(out);
    return true;
}

namespace {

// What the values made of this one ask for.
enum Need : uint8_t {
    kNone,
    kSharp,  // an exponent or a divisor: made of directions that are normalized with half precision at best
    kEvery,  // a texture coordinate or a depth: every bit counts
};
// How large, and how exact, a value has to be taken for.
enum Kind : uint8_t {
    kUnset,
    kColor,    // a colour, a direction, a factor: fits half precision
    kSetting, // a number set by the game: fine next to a colour, by itself it can be anything
    kExact,    // positions, texture coordinates, depths
};

struct Colors {
    const Shader& s;
    std::vector<uint8_t> kind;
    std::vector<uint8_t> needed;
    std::vector<bool> extreme;  // constants that half precision has no room for
    bool surface = false;       // a material, not a pass over the whole screen: those add up small differences
    std::vector<bool> screen;   // made of the position on the screen or in the world

    explicit Colors(const Shader& shader) : s(shader), kind(s.bound, kUnset), needed(s.bound, kNone), extreme(s.bound), screen(s.bound) {}

    uint32_t Root(uint32_t pointer) const {
        while (const uint32_t* chain = s.Def(pointer, kAccessChain)) pointer = chain[3];
        return pointer;
    }
    uint32_t Storage(uint32_t variable) const {
        const uint32_t* v = s.Def(variable, kVariable);
        return v ? v[3] : ~0u;
    }
    bool Local(uint32_t variable) const { return Storage(variable) == kFunctionStorage || Storage(variable) == kPrivate; }
    // Scalars and vectors of float.
    bool IsFloat(uint32_t type) const {
        if (const uint32_t* v = s.Def(type, kTypeVector)) type = v[2];
        const uint32_t* f = s.Def(type, kTypeFloat);
        return f && f[2] == 32;
    }

    static bool Arithmetic(uint32_t op) { return (op >= kFNegate && op <= kDot) && op != 128 && op != 130 && op != 132 && op != 134 && op != 135 && op != 137 && op != 138 && op != 139; }

    bool Cube(const Instruction& in) const {
        const uint32_t* image = s.of[in.w[3]];
        const uint32_t* type = image ? s.Def(image[1], kTypeSampledImage) : nullptr;
        const uint32_t* plain = type ? s.Def(type[2], kTypeImage) : nullptr;
        return plain && plain[3] == kCube;
    }

    // Calls f(id, need) for the values an instruction works on.
    template <class F>
    void Operands(const Instruction& in, F f) const {
        const uint32_t* w = in.w;
        const auto rest = [&](uint32_t from, Need need) { for (uint32_t i = from; i < in.count; ++i) f(w[i], need); };
        switch (in.op) {
            case kExtInst: {
                const uint32_t e = w[4];
                const bool plain = e == kFAbs || e == kFSign || e == kFMin || e == kFMax || e == kFClamp || e == kFMix || e == kStep || e == kSmoothStep || e == kFma || e == kSqrt || e == kNormalize ||
                                   e == kReflect || e == kCross || e == kNMin || e == kNMax || e == kNClamp;
                const bool sharp = e == kPow || e == kExp || e == kExp2 || e == kLog || e == kLog2 || e == kInverseSqrt || e == kLength;
                rest(5, plain ? kNone : sharp ? kSharp : kEvery);
                break;
            }
            case kCompositeExtract: f(w[3], kNone); break;
            case kVectorShuffle: case kCompositeInsert: f(w[3], kNone), f(w[4], kNone); break;
            case kCompositeConstruct: case kCopyObject: rest(3, kNone); break;
            case kSelect: f(w[4], kNone), f(w[5], kNone); break;
            case kPhi: for (uint32_t i = 3; i + 1 < in.count; i += 2) f(w[i], kNone); break;
            case kFDiv: f(w[3], kNone), f(w[4], kSharp); break;
            case kSampleImplicit: case kSampleExplicit:
                f(w[3], kNone);
                f(w[4], Cube(in) ? kSharp : kEvery);
                rest(6, kEvery);
                break;
            default:
                if (Arithmetic(in.op)) rest(3, kNone);
                else if (in.op >= kFOrdEqual && in.op <= kFUnordGreaterEqual) rest(3, kNone);
                else if (in.op != kLoad && in.op != kStore && in.op != kAccessChain && in.op != kVariable && !NoResult(in.op) && in.op != kLabel) rest(3, kEvery);
        }
    }

    // What a load finds: the stores before it in its block, if one of them is of the whole variable.
    uint8_t Loaded(size_t at) const {
        const uint32_t pointer = s.all[at].w[3], variable = Root(pointer);
        if (!Local(variable)) return kind[variable];
        uint8_t worst = kUnset;
        for (size_t i = at; i-- > s.body && s.all[i].op != kLabel;) {
            const Instruction& in = s.all[i];
            if (in.op != kStore || Root(in.w[1]) != variable) continue;
            worst = std::max(worst, kind[in.w[2]]);
            if (in.w[1] == variable) return worst;
        }
        return kind[variable];
    }

    uint8_t Texture(const Instruction& in, const std::vector<uint8_t>& parts) const {
        if (Cube(in)) return kColor;
        // Of a depth only the first channel is read. Materials find it by the position on the screen.
        return in.op == kSampleImplicit && ((parts[in.w[2]] & ~1) || (surface && !screen[in.w[4]])) ? kColor : kExact;
    }

    void Run() {
        // Which channels of a texture are read.
        std::vector<uint8_t> parts(s.bound, 0);
        for (size_t i = s.body; i < s.all.size(); ++i) {
            const Instruction& in = s.all[i];
            if (in.op == kCompositeExtract) {
                parts[in.w[3]] |= 1 << (in.w[4] & 7);
            } else if (in.op == kVectorShuffle) {
                const uint32_t* first = s.of[in.w[3]];
                const uint32_t* type = first ? s.Def(first[1], kTypeVector) : nullptr;
                const uint32_t n = type ? type[3] : 4;
                for (uint32_t k = 5; k < in.count; ++k) {
                    if (in.w[k] == ~0u) continue;
                    if (in.w[k] < n) parts[in.w[3]] |= 1 << in.w[k];
                    else parts[in.w[4]] |= 1 << ((in.w[k] - n) & 7);
                }
            } else {
                Operands(in, [&](uint32_t id, Need) { parts[id] = 0xff; });
                if (in.op == kStore) parts[in.w[2]] = 0xff;
            }
        }

        std::map<uint32_t, std::string> names;
        for (size_t i = 0; i < s.body; ++i) {
            const Instruction& in = s.all[i];
            if (in.op == kName && in.count > 2) names[in.w[1]] = std::string(reinterpret_cast<const char*>(in.w + 2), strnlen(reinterpret_cast<const char*>(in.w + 2), (in.count - 2) * 4));
            if (in.op == kConstant && IsFloat(in.w[1])) {
                const float f = std::fabs(Float(in.w[3]));
                kind[in.w[2]] = kColor;
                extreme[in.w[2]] = !(f <= 4096) || (f != 0 && f < 1e-3f);
            }
            if (in.op == kConstantComposite) {
                kind[in.w[2]] = kColor;
                for (uint32_t k = 3; k < in.count; ++k) extreme[in.w[2]] = extreme[in.w[2]] || extreme[in.w[k]];
            }
            if (in.op == kVariable) {
                const uint32_t storage = in.w[3], id = in.w[2];
                if (storage == kUniform || storage == kPushConstant || storage == kUniformConstant) kind[id] = kSetting;
                if (storage == kInput) {
                    // The rows of the matrix from surface to world, and vertex colours.
                    const std::string& n = names[id];
                    screen[id] = n == "gl_FragCoord" || n == "in_TEXCOORD8";
                    surface = surface || n == "in_TEXCOORD8";
                    kind[id] = n == "in_TEXCOORD10" || n == "in_TEXCOORD11" || n.compare(0, 8, "in_COLOR") == 0 ? kColor : kExact;
                }
            }
        }

        for (bool changed = true; changed;) {
            changed = false;
            const auto raise = [&](uint32_t id, uint8_t k) {
                if (k > kind[id]) kind[id] = k, changed = true;
            };
            for (size_t i = s.body; i < s.all.size(); ++i) {
                const Instruction& in = s.all[i];
                const uint32_t* w = in.w;
                const auto see = [&](uint32_t id) {
                    if (!screen[id]) screen[id] = true, changed = true;
                };
                if (in.op == kStore) {
                    const uint32_t v = Root(w[1]);
                    if (Local(v)) raise(v, kind[w[2]]);
                    if (screen[w[2]]) see(v);
                    continue;
                }
                if (NoResult(in.op) || in.op == kLabel || in.op == kAccessChain || in.op == kVariable || in.count < 3) continue;
                if (in.op == kLoad) {
                    if (IsFloat(w[1])) raise(w[2], Loaded(i));
                    if (screen[Root(w[3])]) see(w[2]);
                    continue;
                }
                bool seen = in.op == kFDiv;
                Operands(in, [&](uint32_t id, Need) { seen = seen || screen[id]; });
                if (seen) see(w[2]);
                if (!IsFloat(w[1])) continue;
                if (in.op >= kSampleImplicit && in.op <= 98) {
                    raise(w[2], Texture(in, parts));
                    continue;
                }
                const uint32_t e = in.op == kExtInst ? w[4] : 0;
                uint8_t worst = kUnset, best = kExact;
                Operands(in, [&](uint32_t id, Need) {
                    if (!kind[id]) return;
                    worst = std::max(worst, kind[id]), best = std::min(best, kind[id]);
                });
                const bool math = Arithmetic(in.op) || in.op == kVectorShuffle || in.op == kCompositeConstruct || in.op == kCompositeExtract || in.op == kCompositeInsert || in.op == kCopyObject ||
                                  in.op == kSelect || in.op == kPhi || in.op == kExtInst;
                if (in.op == 111 || in.op == 112) raise(w[2], kSetting);  // from a whole number
                else if (!math) raise(w[2], kExact);
                else if (e == kNormalize || e == kFClamp || e == kNClamp || e == kExp2 || e == kPow || e == kFract || e == kSin || e == kCos || e == kFSign || e == kStep || e == kSmoothStep) raise(w[2], worst ? kColor : kUnset);
                else if (worst == kSetting && best == kColor && (Arithmetic(in.op) || e == kFMix || e == kFMin || e == kFMax)) raise(w[2], kColor);
                else raise(w[2], worst);
            }
        }

        for (bool changed = true; changed;) {
            changed = false;
            const auto need = [&](uint32_t id, uint8_t n) {
                if (n > needed[id]) needed[id] = n, changed = true;
            };
            for (size_t i = s.all.size(); i-- > s.body;) {
                const Instruction& in = s.all[i];
                const uint32_t* w = in.w;
                if (in.op == kStore) {
                    need(w[2], needed[Root(w[1])]);
                    continue;
                }
                if (NoResult(in.op) || in.op == kLabel || in.op == kVariable || in.count < 3) continue;
                if (in.op == kLoad) {
                    need(Root(w[3]), needed[w[2]]);
                    continue;
                }
                const bool texture = in.op == kSampleImplicit || in.op == kSampleExplicit;
                const bool direction = in.op == kExtInst && w[4] == kNormalize;
                Operands(in, [&](uint32_t id, Need own) {
                    const uint8_t above = texture || (direction && needed[w[2]] == kSharp) ? kNone : needed[w[2]];
                    need(id, std::max<uint8_t>(own, above));
                });
            }
        }
    }

    bool Relaxed(const Instruction& in) const {
        if (NoResult(in.op) || in.op == kLabel || in.op == kAccessChain || in.count < 4 || !IsFloat(in.w[1])) return false;
const bool direction = in.op == kExtInst && in.w[4] == kNormalize;
        if (kind[in.w[2]] != kColor || needed[in.w[2]] > (direction ? kSharp : kNone)) return false;
        if (in.op == kLoad) return Local(Root(in.w[3])) || Storage(Root(in.w[3])) == kInput;
        if (in.op == kSampleImplicit || in.op == kSampleExplicit) return true;
        if (!Arithmetic(in.op) && in.op != kExtInst && in.op != kVectorShuffle && in.op != kCompositeConstruct && in.op != kCompositeExtract && in.op != kSelect) return false;
        bool fits = true;
        Operands(in, [&](uint32_t id, Need need) { fits = fits && need == kNone && !extreme[id] && (kind[id] == kColor || kind[id] == kSetting); });
        return fits;
    }
};

}  // namespace

bool RelaxColors(Words& code) {
    Shader s;
    if (!Parse(code, s)) return false;
    Colors colors(s);
    colors.Run();
    if (!colors.surface) return false;
    Words marks;
    for (size_t i = s.body; i < s.all.size(); ++i) {
        const Instruction& in = s.all[i];
        if (colors.Relaxed(in)) Emit(marks, kDecorate, {in.w[2], kRelaxedPrecision});
        if (in.op == kVariable && colors.kind[in.w[2]] == kColor && !colors.needed[in.w[2]]) {
            const uint32_t* pointer = s.Def(in.w[1], kTypePointer);
            if (pointer && colors.IsFloat(pointer[3])) Emit(marks, kDecorate, {in.w[2], kRelaxedPrecision});
        }
    }
    if (marks.empty()) return false;
    code.insert(code.begin() + s.decorations, marks.begin(), marks.end());
    return true;
}

// if (texture.a - limit < 0) discard;
bool KeepPixels(Words& code, Slot& alpha) {
    Shader s;
    if (!Parse(code, s)) return false;
    const Instruction *kill = nullptr, *branch = nullptr, *merge = nullptr;
    uint32_t block = 0;
    for (size_t i = s.body; i < s.all.size(); ++i) {
        if (s.all[i].op != kKill) continue;
        if (kill || i < 3 || s.all[i - 1].op != kLabel || s.all[i - 2].op != kBranchConditional || s.all[i - 3].op != kSelectionMerge) return false;
        kill = &s.all[i];
        block = s.all[i - 1].w[1];
        branch = &s.all[i - 2];
        merge = &s.all[i - 3];
    }
    if (!kill || branch->w[2] != block || branch->w[3] != merge->w[1]) return false;
    const uint32_t* less = s.Def(branch->w[1], kFOrdLessThan);
    const uint32_t* zero = less ? s.Def(less[4], kConstant) : nullptr;
    const uint32_t* sum = less ? s.Def(less[3], kFAdd) : nullptr;
    if (!zero || !sum || Float(zero[3]) != 0) return false;
    const uint32_t* value = s.Def(sum[3], kCompositeExtract);
    const uint32_t* limit = s.Def(sum[4], kConstant);
    if (!value || !limit || *value >> 16 != 5 || value[4] != 3 || !(1 + Float(limit[3]) >= 0)) return false;
    const uint32_t* sample = s.Def(value[3], kSampleImplicit);
    const uint32_t* texture = sample ? s.Def(sample[3], kLoad) : nullptr;
    if (!texture) return false;
    bool set = false, binding = false;
    for (const Instruction& in : s.all) {
        if (in.op != kDecorate || in.w[1] != texture[3]) continue;
        if (in.w[2] == kDescriptorSet) alpha.set = in.w[3], set = true;
        if (in.w[2] == kBinding) alpha.binding = in.w[3], binding = true;
    }
    if (!set || !binding) return false;
    const size_t at = kill->w - code.data();
    const uint32_t go[] = {2u << 16 | kBranch, merge->w[1]};
    code[at] = go[0];
    code.insert(code.begin() + at + 1, go[1]);
    return true;
}

// The matrix of a bone is three texels of a buffer.
bool ReadsBones(const Words& code) {
    int reads = 0;
    for (size_t i = kHeader; i < code.size() && code[i] >> 16; i += code[i] >> 16) reads += (code[i] & 0xffff) == kImageFetch;
    return reads >= 3;
}
