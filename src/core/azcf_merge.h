#pragma once
#include "azcf.h"
#include <cstdint>
#include <vector>

namespace gtmf::azcf {

bool cells_equal(const Cell& a, const Cell& b);
bool rows_equal(const std::vector<Cell>& a, const std::vector<Cell>& b);

// Lossless 3-way AZCF tree merge.
// `mod_docs_low_to_high` MUST be ordered from lowest priority to highest priority
// so higher-priority mods win on conflicting edits to the same row or key.
Document merge_azcf_3way(const Document& base_doc, const std::vector<Document>& mod_docs_low_to_high);

// Generates a valid GRAVITECH3 desc.addpack for the auto-generated _gtmf_merged patch addon.
std::vector<uint8_t> build_merged_desc_addpack();

} // namespace gtmf::azcf
