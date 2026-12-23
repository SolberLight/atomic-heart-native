// hp_lsfg_trans.cpp - DXBC -> SPIR-V for the frame generation shaders (gfx/lsfg), with DXVK 2.7.1's compiler.
//
// lsfg-vk 1.0.0 translated Lossless Scaling's compute shaders with a standalone copy of an older DXVK
// DXBC compiler (its dxbc submodule, whose repository no longer exists), whose output binds every
// resource on its own in set 0. lsfg-vk's backend relies on that: it binds, in set 0 and in this
// order, the constant buffers, samplers, sampled images and storage images of each shader.
//
// DXVK 2.7.1's compiler has a different binding model: samplers come from a global sampler heap (a
// runtime array of samplers) indexed by 16-bit values in a push constant block, and set numbers are
// placeholders DXVK fills in later. rebind() turns its output into the layout the backend expects:
//   - each heap access becomes an access to one sampler variable per sampler slot (slot = push data
//     member and bit offset of its index), and the index loads are deleted once nothing uses them;
//   - every resource goes to set 0, with bindings numbered constant buffers, samplers, sampled
//     images, storage images, then anything else, each group in declaration order.
// The result validates (spirv-val, Vulkan 1.3) and compiles on Turnip for all of LSFG 3.1's shaders.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../dxbc/dxbc_modinfo.h"
#include "../dxbc/dxbc_module.h"
#include "../dxbc/dxbc_reader.h"
#include "../util/log/log.h"

using namespace dxvk;

namespace {

  enum : uint32_t {
    SpvOpEntryPoint = 15, SpvOpTypeImage = 25, SpvOpTypeSampler = 26, SpvOpTypeArray = 28,
    SpvOpTypeRuntimeArray = 29, SpvOpTypeStruct = 30, SpvOpTypePointer = 32, SpvOpConstant = 43,
    SpvOpFunction = 54, SpvOpVariable = 59, SpvOpLoad = 61, SpvOpAccessChain = 65, SpvOpDecorate = 71,
    SpvOpBitFieldUExtract = 203,
    SpvDecBinding = 33, SpvDecSet = 34,
    SpvScUniformConstant = 0, SpvScUniform = 2, SpvScPushConstant = 9,
  };
  using Ins = std::vector<uint32_t>;

  uint32_t opOf(const Ins& x) { return x[0] & 0xffffu; }
  bool isIndexOp(const Ins& x) {
    uint32_t o = opOf(x);
    return (o == SpvOpLoad || o == SpvOpAccessChain || o == SpvOpBitFieldUExtract) && x.size() > 3;
  }

  std::vector<uint32_t> rebind(const uint32_t* w, size_t n) {
    std::vector<uint32_t> header(w, w + 5);
    uint32_t bound = w[3];
    std::vector<Ins> ins;
    for (size_t i = 5; i < n;) {
      uint32_t wc = w[i] >> 16;
      if (!wc || i + wc > n) break;
      ins.emplace_back(w + i, w + i + wc);
      i += wc;
    }

    std::unordered_map<uint32_t, size_t> types, vars, defs;
    std::unordered_map<uint32_t, uint32_t> consts;
    for (size_t k = 0; k < ins.size(); k++) {
      const Ins& x = ins[k];
      uint32_t o = opOf(x);
      if ((o == SpvOpTypeSampler || o == SpvOpTypeImage || o == SpvOpTypeRuntimeArray || o == SpvOpTypeArray
        || o == SpvOpTypeStruct || o == SpvOpTypePointer) && x.size() > 1)
        types[x[1]] = k;
      if (o == SpvOpConstant && x.size() > 3) consts[x[2]] = x[3];
      if (o == SpvOpVariable && x.size() > 3) vars[x[2]] = k;
      if (isIndexOp(x)) defs[x[2]] = k;
    }
    auto typeOf = [&](uint32_t id) -> const Ins* {
      auto it = types.find(id);
      return it == types.end() ? nullptr : &ins[it->second];
    };
    auto pointee = [&](uint32_t var) -> const Ins* {
      const Ins* p = typeOf(ins[vars.at(var)][1]);
      return p && p->size() > 3 ? typeOf((*p)[3]) : nullptr;
    };
    auto storage = [&](uint32_t var) { return ins[vars.at(var)][3]; };
    auto constOr0 = [&](uint32_t id) { auto it = consts.find(id); return it == consts.end() ? 0u : it->second; };

    uint32_t heap = 0, push = 0;
    for (const auto& v : vars) {
      if (storage(v.first) == SpvScPushConstant) push = v.first;
      if (storage(v.first) == SpvScUniformConstant) {
        const Ins* t = pointee(v.first);
        if (t && opOf(*t) == SpvOpTypeRuntimeArray && t->size() > 2) {
          const Ins* e = typeOf((*t)[2]);
          if (e && opOf(*e) == SpvOpTypeSampler) heap = v.first;
        }
      }
    }

    // heap accesses -> sampler slot (push data member, bit offset of the index)
    using Slot = std::pair<uint32_t, uint32_t>;
    std::map<size_t, Slot> slotOf;
    std::vector<Slot> slots;
    std::unordered_set<uint32_t> candidates;
    if (heap) {
      for (size_t k = 0; k < ins.size(); k++) {
        const Ins& x = ins[k];
        if (opOf(x) != SpvOpAccessChain || x.size() != 5 || x[3] != heap) continue;
        uint32_t member = 0, offset = 0;
        auto d = defs.find(x[4]);
        if (d != defs.end() && opOf(ins[d->second]) == SpvOpBitFieldUExtract && ins[d->second].size() > 4) {
          const Ins& e = ins[d->second];
          candidates.insert(e[2]);
          offset = constOr0(e[4]);
          d = defs.find(e[3]);
        }
        if (d != defs.end() && opOf(ins[d->second]) == SpvOpLoad) {
          const Ins& l = ins[d->second];
          candidates.insert(l[2]);
          auto a = defs.find(l[3]);
          if (a != defs.end()) {
            const Ins& ac = ins[a->second];
            if (opOf(ac) == SpvOpAccessChain && ac.size() >= 5 && ac[3] == push) {
              candidates.insert(ac[2]);
              member = constOr0(ac[4]);
            }
          }
        }
        Slot s(member, offset);
        slotOf[k] = s;
        if (std::find(slots.begin(), slots.end(), s) == slots.end()) slots.push_back(s);
      }
    }
    std::sort(slots.begin(), slots.end());
    std::map<Slot, uint32_t> newVar;
    std::vector<uint32_t> newIds;
    for (const Slot& s : slots) { newVar[s] = bound; newIds.push_back(bound++); }

    // rewrite the heap accesses and the entry point's interface
    uint32_t samplerPtr = 0;
    std::vector<Ins> out;
    out.reserve(ins.size() + slots.size());
    for (size_t k = 0; k < ins.size(); k++) {
      Ins x = ins[k];
      auto s = slotOf.find(k);
      if (s != slotOf.end()) {
        samplerPtr = x[1];
        x = { (4u << 16) | SpvOpAccessChain, x[1], x[2], newVar[s->second] };
      } else if (opOf(x) == SpvOpEntryPoint && heap) {
        size_t nameEnd = 3;
        while (nameEnd < x.size()) {
          uint32_t wd = x[nameEnd++];
          if (!(wd & 0xffu) || !(wd & 0xff00u) || !(wd & 0xff0000u) || !(wd & 0xff000000u)) break;
        }
        Ins y(x.begin(), x.begin() + nameEnd);
        for (size_t j = nameEnd; j < x.size(); j++)
          if (x[j] != heap) y.push_back(x[j]);
        y.insert(y.end(), newIds.begin(), newIds.end());
        y[0] = (uint32_t(y.size()) << 16) | SpvOpEntryPoint;
        x = std::move(y);
      }
      out.push_back(std::move(x));
    }

    // delete the index computations nothing references any more (word counts over-approximate uses)
    std::unordered_map<uint32_t, uint32_t> counts;
    for (const Ins& x : out)
      for (size_t j = 1; j < x.size(); j++) counts[x[j]]++;
    std::unordered_set<uint32_t> removed;
    for (bool changed = true; changed;) {
      changed = false;
      for (const Ins& x : out) {
        if (!isIndexOp(x) || !candidates.count(x[2]) || removed.count(x[2]) || counts[x[2]] > 1) continue;
        removed.insert(x[2]);
        for (size_t j = 1; j < x.size(); j++) counts[x[j]]--;
        changed = true;
      }
    }
    out.erase(std::remove_if(out.begin(), out.end(), [&](const Ins& x) {
      return isIndexOp(x) && removed.count(x[2]);
    }), out.end());

    // the sampler variables, after all types (before the first function)
    if (!newIds.empty() && samplerPtr) {
      auto f = std::find_if(out.begin(), out.end(), [](const Ins& x) { return opOf(x) == SpvOpFunction; });
      std::vector<Ins> nv;
      for (uint32_t v : newIds) nv.push_back({ (4u << 16) | SpvOpVariable, samplerPtr, v, SpvScUniformConstant });
      out.insert(f, nv.begin(), nv.end());
    }

    // bindings: constant buffers, samplers, sampled images, storage images, the rest
    std::vector<uint32_t> all;
    for (const Ins& x : out)
      if (opOf(x) == SpvOpDecorate && x.size() > 3 && x[2] == SpvDecBinding && x[1] != heap) all.push_back(x[1]);
    all.insert(all.end(), newIds.begin(), newIds.end());
    auto category = [&](uint32_t v) -> int {
      if (std::find(newIds.begin(), newIds.end(), v) != newIds.end()) return 1;
      if (!vars.count(v)) return 4;
      if (storage(v) == SpvScUniform) return 0;
      const Ins* t = pointee(v);
      while (t && (opOf(*t) == SpvOpTypeArray || opOf(*t) == SpvOpTypeRuntimeArray) && t->size() > 2) t = typeOf((*t)[2]);
      if (t && opOf(*t) == SpvOpTypeImage && t->size() > 7) return (*t)[7] == 1 ? 2 : 3;
      if (t && opOf(*t) == SpvOpTypeSampler) return 1;
      return 4;
    };
    std::vector<uint32_t> order = all;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return category(a) < category(b); });
    std::unordered_map<uint32_t, uint32_t> binding;
    for (uint32_t i = 0; i < order.size(); i++) binding[order[i]] = i;

    header[3] = bound;
    std::vector<uint32_t> res = header;
    bool decorated = newIds.empty();
    for (const Ins& x : out) {
      Ins y = x;
      if (opOf(y) == SpvOpDecorate && y.size() > 3 && binding.count(y[1]) && (y[2] == SpvDecBinding || y[2] == SpvDecSet))
        y[3] = y[2] == SpvDecBinding ? binding[y[1]] : 0u;
      res.insert(res.end(), y.begin(), y.end());
      if (!decorated && opOf(x) == SpvOpDecorate && x.size() > 3 && x[1] == heap && x[2] == SpvDecBinding) {
        for (uint32_t v : newIds) {
          res.insert(res.end(), { (4u << 16) | SpvOpDecorate, v, SpvDecSet, 0u });
          res.insert(res.end(), { (4u << 16) | SpvOpDecorate, v, SpvDecBinding, binding[v] });
        }
        decorated = true;
      }
    }
    if (!decorated) throw DxvkError("sampler heap without a binding decoration");
    return res;
  }

}

extern "C" int hp_lsfg_translate(const uint8_t* dxbc, size_t size, uint8_t** spirv, size_t* spirvSize) {
  try {
    DxbcReader reader(reinterpret_cast<const char*>(dxbc), size);
    DxbcModule module(reader);
    const DxbcModuleInfo info{};
    Rc<DxvkShader> shader = module.compile(info, "lsfg");
    SpirvCodeBuffer code = shader->getRawCode();
    std::vector<uint32_t> words = rebind(code.data(), code.size() / sizeof(uint32_t));

    *spirvSize = words.size() * sizeof(uint32_t);
    *spirv = static_cast<uint8_t*>(std::malloc(*spirvSize));
    if (!*spirv) return 1;
    std::memcpy(*spirv, words.data(), *spirvSize);
    return 0;
  } catch (const std::exception& e) {
    Logger::err(str::format("hp: frame generation shader translation failed: ", e.what()));
  } catch (const DxvkError& e) {
    Logger::err(str::format("hp: frame generation shader translation failed: ", e.message()));
  } catch (...) {
    Logger::err("hp: frame generation shader translation failed");
  }
  return 1;
}
