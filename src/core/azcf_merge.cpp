#include "azcf_merge.h"

#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace gtmf::azcf {

namespace {

bool float_bits_equal(float a, float b) {
    uint32_t ua = 0, ub = 0;
    std::memcpy(&ua, &a, 4);
    std::memcpy(&ub, &b, 4);
    return ua == ub;
}

std::string cell_key_string(const Cell& c) {
    switch (c.fmt) {
        case 's': return "s:" + c.str_val;
        case 'u': return "u:" + std::to_string(c.u_val);
        case 'i': return "i:" + std::to_string(c.i_val);
        default: return {};
    }
}

bool is_col0_unique(const Block& blk) {
    if (blk.fmt.empty()) return false;
    char kfmt = blk.fmt[0];
    if (kfmt != 's' && kfmt != 'u' && kfmt != 'i') return false;
    std::unordered_set<std::string> seen;
    seen.reserve(blk.rows.size());
    for (const auto& r : blk.rows) {
        if (r.empty()) return false;
        if (!seen.insert(cell_key_string(r[0])).second) return false;
    }
    return true;
}

uint32_t clone_subtree(Document& dst, const Document& src, uint32_t src_idx) {
    uint32_t new_idx = static_cast<uint32_t>(dst.blocks.size());
    Block copy = src.blocks[src_idx];
    copy.idx = new_idx;
    std::vector<uint32_t> src_children = copy.children;
    copy.children.clear();
    dst.blocks.push_back(std::move(copy));

    std::vector<uint32_t> new_children;
    new_children.reserve(src_children.size());
    for (uint32_t ci : src_children) {
        new_children.push_back(clone_subtree(dst, src, ci));
    }
    dst.blocks[new_idx].children = std::move(new_children);
    return new_idx;
}

void merge_block_recursive(
    Document& res,
    uint32_t res_idx,
    const Document* base, // nullptr when merging into a newly added non-vanilla block
    uint32_t base_idx,
    const Document& mod,
    uint32_t mod_idx
) {
    const Block& mod_blk = mod.blocks[mod_idx];
    const Block* base_blk = base ? &base->blocks[base_idx] : nullptr;

    // 1. Merge KV pairs (type 1)
    if (mod_blk.type == 1 && res.blocks[res_idx].type == 1) {
        std::unordered_map<std::string, const Cell*> base_kv;
        if (base_blk && base_blk->type == 1) {
            for (const auto& e : base_blk->kv) base_kv[e.key] = &e.val;
        }
        auto& res_kv = res.blocks[res_idx].kv;
        for (const auto& e : mod_blk.kv) {
            auto bit = base_kv.find(e.key);
            bool changed = (bit == base_kv.end()) || !cells_equal(e.val, *bit->second);
            if (!changed) continue;
            bool updated = false;
            for (auto& re : res_kv) {
                if (re.key == e.key) {
                    re.val = e.val;
                    updated = true;
                    break;
                }
            }
            if (!updated) res_kv.push_back(e);
        }
    }

    // 2. Merge row tables (type 2)
    if (mod_blk.type == 2 && res.blocks[res_idx].type == 2 && mod_blk.fmt == res.blocks[res_idx].fmt) {
        auto& res_rows = res.blocks[res_idx].rows;
        bool use_col0_key = (!base_blk || is_col0_unique(*base_blk)) && is_col0_unique(mod_blk) && is_col0_unique(res.blocks[res_idx]);

        if (use_col0_key) {
            std::unordered_map<std::string, const std::vector<Cell>*> base_map;
            if (base_blk && base_blk->type == 2) {
                base_map.reserve(base_blk->rows.size());
                for (const auto& r : base_blk->rows) {
                    base_map[cell_key_string(r[0])] = &r;
                }
            }
            std::unordered_map<std::string, size_t> res_map;
            res_map.reserve(res_rows.size() + mod_blk.rows.size());
            for (size_t i = 0; i < res_rows.size(); ++i) {
                res_map[cell_key_string(res_rows[i][0])] = i;
            }

            for (const auto& row : mod_blk.rows) {
                std::string k = cell_key_string(row[0]);
                auto bit = base_map.find(k);
                if (bit == base_map.end() || !rows_equal(row, *bit->second)) {
                    auto rit = res_map.find(k);
                    if (rit != res_map.end()) {
                        res_rows[rit->second] = row;
                    } else {
                        res_map[k] = res_rows.size();
                        res_rows.push_back(row);
                    }
                }
            }
        } else {
            // Non-unique column-0 table (e.g. qbattle/ccombat, ui_params/managed, ui_params/shells):
            // Append any row added by this mod that is not already in base or result.
            for (const auto& row : mod_blk.rows) {
                bool in_base = false;
                if (base_blk && base_blk->type == 2) {
                    for (const auto& br : base_blk->rows) {
                        if (rows_equal(row, br)) { in_base = true; break; }
                    }
                }
                if (in_base) continue;

                bool in_res = false;
                for (const auto& rr : res_rows) {
                    if (rows_equal(row, rr)) { in_res = true; break; }
                }
                if (!in_res) res_rows.push_back(row);
            }
        }
    }

    // 3. Merge named child sub-blocks recursively
    // Snapshot child indices because clone_subtree may reallocate res.blocks!
    std::unordered_map<std::string, uint32_t> base_child_map;
    if (base_blk) {
        for (uint32_t ci : base_blk->children) {
            base_child_map.emplace(base->blocks[ci].name, ci);
        }
    }
    std::unordered_map<std::string, uint32_t> res_child_map;
    for (uint32_t ci : res.blocks[res_idx].children) {
        res_child_map.emplace(res.blocks[ci].name, ci);
    }

    for (uint32_t mod_ci : mod_blk.children) {
        const std::string& cname = mod.blocks[mod_ci].name;
        auto bit = base_child_map.find(cname);
        auto rit = res_child_map.find(cname);

        if (bit != base_child_map.end() && rit != res_child_map.end()) {
            merge_block_recursive(res, rit->second, base, bit->second, mod, mod_ci);
        } else if (bit == base_child_map.end() && rit != res_child_map.end()) {
            // Two mods both added a new child block with the same name -> merge higher priority on top
            merge_block_recursive(res, rit->second, nullptr, 0, mod, mod_ci);
        } else if (rit == res_child_map.end()) {
            // New child subtree added by this mod!
            uint32_t cloned_idx = clone_subtree(res, mod, mod_ci);
            res.blocks[res_idx].children.push_back(cloned_idx);
            res_child_map[cname] = cloned_idx;
        }
    }
}

} // namespace

bool cells_equal(const Cell& a, const Cell& b) {
    if (a.fmt != b.fmt) return false;
    switch (a.fmt) {
        case 's': return a.str_val == b.str_val;
        case 'u': return a.u_val == b.u_val;
        case 'i': return a.i_val == b.i_val;
        case 'b': return a.b_val == b.b_val;
        case 'f': return float_bits_equal(a.f_val, b.f_val);
        case 'v':
            for (int k = 0; k < 4; ++k) if (!float_bits_equal(a.v_val[k], b.v_val[k])) return false;
            return true;
        case 'a': return a.a_val == b.a_val;
        default: return false;
    }
}

bool rows_equal(const std::vector<Cell>& a, const std::vector<Cell>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!cells_equal(a[i], b[i])) return false;
    }
    return true;
}

Document merge_azcf_3way(const Document& base_doc, const std::vector<Document>& mod_docs_low_to_high) {
    Document result = base_doc;
    if (result.blocks.empty()) return result;

    for (const auto& mod_doc : mod_docs_low_to_high) {
        if (mod_doc.blocks.empty()) continue;
        merge_block_recursive(result, 0, &base_doc, 0, mod_doc, 0);
    }

    for (uint32_t i = 0; i < result.blocks.size(); ++i) {
        result.blocks[i].idx = i;
    }
    return result;
}

std::vector<uint8_t> build_merged_desc_addpack() {
    Document doc;
    doc.name = "gtmf_merged_desc";

    Block root;
    root.idx = 0;
    root.name = "";
    root.type = 0;
    root.children = {1, 2, 3};

    Block upd;
    upd.idx = 1;
    upd.name = "i_updater:updater";
    upd.type = 1;
    upd.kv = {
        {"path", Cell::make_str("_gtmf_merged")},
        {"desc", Cell::make_str("")},
        {"authors", Cell::make_str("GTMF Mod Manager")},
        {"version", Cell::make_u32(100u)},
        {"type", Cell::make_u32(1313096769u)},
        {"clear_prev", Cell::make_bool(true)},
        {"no_check_loc", Cell::make_bool(true)},
        {"eng_ver", Cell::make_u32(1536u)},
        {"sys_path", Cell::make_str("")},
        {"recover", Cell::make_str("")},
        {"id", Cell::make_str("gtmf")},
    };

    Block ldef;
    ldef.idx = 2;
    ldef.name = "loc_def";
    ldef.type = 1;
    ldef.kv = {{"desc", Cell::make_str("GTMF Auto-Merged Compatibility Patch")}};

    Block lrus;
    lrus.idx = 3;
    lrus.name = "loc_rus";
    lrus.type = 1;
    lrus.kv = {{"desc", Cell::make_str("GTMF Auto-Merged Compatibility Patch")}};

    doc.blocks = {std::move(root), std::move(upd), std::move(ldef), std::move(lrus)};
    return write_azcf(doc);
}

} // namespace gtmf::azcf
