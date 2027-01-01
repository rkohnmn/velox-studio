#include "velox/schema_engine.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace velox {

namespace {

std::string toLower(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(std::string_view sv) {
    while (!sv.empty() && (std::isspace(static_cast<unsigned char>(sv.front())) || sv.front() == '`' || sv.front() == '"')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (std::isspace(static_cast<unsigned char>(sv.back())) || sv.back() == ',' || sv.back() == '`' || sv.back() == '"')) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

bool hasUpperCase(std::string_view sv) {
    for (char c : sv) {
        if (std::isupper(static_cast<unsigned char>(c))) return true;
    }
    return false;
}

bool isIdentChar(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) || c == '_' || c == '.' || c == '"' || c == '`';
}

std::string stripSqlLineComments(std::string_view sql) {
    std::string out;
    out.reserve(sql.size());
    bool in_single = false;
    bool in_double = false;
    for (std::size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        if (!in_single && !in_double && c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            while (i < sql.size() && sql[i] != '\n') ++i;
            if (i < sql.size()) out.push_back('\n');
            continue;
        }
        if (c == '\'' && !in_double) in_single = !in_single;
        else if (c == '"' && !in_single) in_double = !in_double;
        out.push_back(c);
    }
    return out;
}

std::size_t findKeyword(const std::string& lower, std::string_view kw, std::size_t from) {
    while (from < lower.size()) {
        const auto pos = lower.find(kw, from);
        if (pos == std::string::npos) return pos;
        const bool left_ok = (pos == 0) || !isIdentChar(lower[pos - 1]);
        const bool right_ok = (pos + kw.size() >= lower.size()) || !isIdentChar(lower[pos + kw.size()]);
        if (left_ok && right_ok) return pos;
        from = pos + 1;
    }
    return std::string::npos;
}

bool atKeyword(std::string_view s, std::size_t i, std::string_view kw) {
    if (i + kw.size() > s.size()) return false;
    for (std::size_t k = 0; k < kw.size(); ++k) {
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(s[i + k]))) != kw[k]) return false;
    }
    const bool left_ok = (i == 0) || !isIdentChar(s[i - 1]);
    const bool right_ok = (i + kw.size() == s.size()) || !isIdentChar(s[i + kw.size()]);
    return left_ok && right_ok;
}

std::vector<std::string> splitSqlList(std::string_view body) {
    std::vector<std::string> parts;
    int depth = 0;
    std::size_t start = 0;
    bool in_single = false;
    bool in_double = false;
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '\'' && !in_double) in_single = !in_single;
        else if (c == '"' && !in_single) in_double = !in_double;
        else if (!in_single && !in_double) {
            if (c == '(') ++depth;
            else if (c == ')' && depth > 0) --depth;
            else if (c == ',' && depth == 0) {
                parts.push_back(trim(body.substr(start, i - start)));
                start = i + 1;
            }
        }
    }
    const std::string last = trim(body.substr(start));
    if (!last.empty()) parts.push_back(last);
    return parts;
}

void markPrimaryKeyColumns(SqlTable& table, std::string_view cols_inside) {
    for (const auto& raw : splitSqlList(cols_inside)) {
        const std::string name = trim(raw);
        for (auto& col : table.columns) {
            if (col.name == name) {
                col.is_primary_key = true;
                col.is_not_null = true;
            }
        }
    }
}

void markForeignKeyColumn(SqlTable& table,
                          const std::string& fk_col,
                          const std::string& target_tbl,
                          const std::string& target_col) {
    for (auto& col : table.columns) {
        if (col.name == fk_col) {
            col.is_foreign_key = true;
            col.fk_target_table = target_tbl;
            col.fk_target_column = target_col;
        }
    }
}

void parseReferences(std::string_view fragment, std::string& target_tbl, std::string& target_col) {
    const std::string lower = toLower(fragment);
    const auto ref_pos = lower.find("references");
    if (ref_pos == std::string::npos) {
        target_tbl.clear();
        target_col = "id";
        return;
    }
    const std::string ref_part = trim(fragment.substr(ref_pos + 10));
    const auto lp = ref_part.find('(');
    const auto rp = ref_part.find(')', lp == std::string::npos ? 0 : lp);
    target_tbl = (lp != std::string::npos) ? trim(ref_part.substr(0, lp)) : trim(ref_part);
    target_col = (lp != std::string::npos && rp != std::string::npos)
                     ? trim(ref_part.substr(lp + 1, rp - lp - 1))
                     : "id";
}

void parseTableItem(SqlTable& table, const std::string& fragment) {
    if (fragment.empty()) return;
    std::string item = fragment;
    std::string lower = toLower(item);

    if (lower.starts_with("constraint")) {
        std::istringstream iss(item);
        std::string tok;
        iss >> tok; // CONSTRAINT
        iss >> tok; // name
        std::string rest;
        std::getline(iss, rest);
        item = trim(rest);
        lower = toLower(item);
    }

    if (lower.starts_with("primary key")) {
        const auto lp = item.find('(');
        const auto rp = item.rfind(')');
        if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
            markPrimaryKeyColumns(table, item.substr(lp + 1, rp - lp - 1));
        }
        return;
    }

    if (lower.starts_with("foreign key") || lower.find("foreign key") == 0) {
        const auto lp = item.find('(');
        const auto rp = item.find(')', lp == std::string::npos ? 0 : lp);
        if (lp != std::string::npos && rp != std::string::npos) {
            const std::string fk_col = trim(item.substr(lp + 1, rp - lp - 1));
            std::string target_tbl;
            std::string target_col;
            parseReferences(item, target_tbl, target_col);
            markForeignKeyColumn(table, fk_col, target_tbl, target_col);
        }
        return;
    }

    if (lower.starts_with("unique") || lower.starts_with("check") || lower.starts_with("exclude")) {
        return;
    }

    SqlColumn col;
    std::size_t i = 0;
    while (i < item.size() && std::isspace(static_cast<unsigned char>(item[i]))) ++i;
    const std::size_t name_start = i;
    if (i < item.size() && (item[i] == '"' || item[i] == '`')) {
        const char quote = item[i++];
        while (i < item.size() && item[i] != quote) ++i;
        if (i < item.size()) ++i;
    } else {
        while (i < item.size() && !std::isspace(static_cast<unsigned char>(item[i]))) ++i;
    }
    col.name = trim(item.substr(name_start, i - name_start));

    while (i < item.size() && std::isspace(static_cast<unsigned char>(item[i]))) ++i;
    const std::size_t type_start = i;
    int depth = 0;
    while (i < item.size()) {
        if (depth == 0 && (atKeyword(item, i, "primary") || atKeyword(item, i, "not") ||
                           atKeyword(item, i, "null") || atKeyword(item, i, "unique") ||
                           atKeyword(item, i, "references") || atKeyword(item, i, "default") ||
                           atKeyword(item, i, "check") || atKeyword(item, i, "collate") ||
                           atKeyword(item, i, "generated") || atKeyword(item, i, "constraint"))) {
            break;
        }
        if (item[i] == '(') ++depth;
        else if (item[i] == ')' && depth > 0) --depth;
        ++i;
    }
    col.raw_type = trim(item.substr(type_start, i - type_start));

    const std::string rest_lower = toLower(item.substr(type_start));
    if (rest_lower.find("primary key") != std::string::npos) {
        col.is_primary_key = true;
        col.is_not_null = true;
    }
    if (rest_lower.find("not null") != std::string::npos) {
        col.is_not_null = true;
    }
    if (rest_lower.find("unique") != std::string::npos) {
        col.is_unique = true;
    }
    if (rest_lower.find("references") != std::string::npos) {
        col.is_foreign_key = true;
        parseReferences(item, col.fk_target_table, col.fk_target_column);
    }
    if (!col.name.empty()) {
        table.columns.push_back(std::move(col));
    }
}

std::string parseSqlName(const std::string& content, std::size_t& i) {
    while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
    const std::size_t start = i;
    if (i < content.size() && (content[i] == '"' || content[i] == '`')) {
        const char quote = content[i++];
        while (i < content.size() && content[i] != quote) ++i;
        if (i < content.size()) ++i;
    } else {
        while (i < content.size() && isIdentChar(content[i])) ++i;
    }
    return trim(content.substr(start, i - start));
}

bool containsBannedSqlToken(std::string_view raw) {
    std::string token;
    auto check = [&]() {
        if (token.empty()) return false;
        const std::string lower = toLower(token);
        token.clear();
        return lower == "drop" || lower == "delete" || lower == "insert" ||
               lower == "update" || lower == "alter" || lower == "truncate" ||
               lower == "grant" || lower == "revoke" || lower == "execute";
    };
    for (char c : raw) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            token.push_back(c);
        } else if (check()) {
            return true;
        }
    }
    return check();
}

std::string sanitizeSqlExpression(std::string_view raw) {
    bool charset_ok = raw.find(';') == std::string_view::npos && raw.find("--") == std::string_view::npos;
    for (char c : raw) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == ' ' || c == '+' || c == '-' || c == '*' ||
              c == '/' || c == '%' || c == '(' || c == ')' || c == ',' || c == '.')) {
            charset_ok = false;
            break;
        }
    }
    if (charset_ok && !containsBannedSqlToken(raw)) {
        return trim(raw);
    }

    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == ' ' || c == '+' || c == '-' || c == '*' ||
            c == '/' || c == '%' || c == '(' || c == ')' || c == ',' || c == '.') {
            out.push_back(c);
        }
    }
    // Collapse leftover comment markers after stripping other punctuation.
    for (;;) {
        const auto pos = out.find("--");
        if (pos == std::string::npos) break;
        out.erase(pos, 2);
    }

    std::string cleaned;
    std::string token;
    auto flush = [&]() {
        if (token.empty()) return;
        const std::string lower = toLower(token);
        const bool banned = (lower == "drop" || lower == "delete" || lower == "insert" ||
                             lower == "update" || lower == "alter" || lower == "truncate" ||
                             lower == "grant" || lower == "revoke" || lower == "execute");
        if (!banned) {
            if (!cleaned.empty()) cleaned.push_back(' ');
            cleaned += token;
        }
        token.clear();
    };
    for (char c : out) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.') {
            token.push_back(c);
        } else {
            flush();
            if (!cleaned.empty() && cleaned.back() != ' ' && c != ' ') cleaned.push_back(' ');
            if (c != ' ') cleaned.push_back(c);
        }
    }
    flush();
    while (!cleaned.empty() && std::isspace(static_cast<unsigned char>(cleaned.front()))) cleaned.erase(cleaned.begin());
    while (!cleaned.empty() && std::isspace(static_cast<unsigned char>(cleaned.back()))) cleaned.pop_back();
    return cleaned.empty() ? "NULL" : cleaned;
}

} // namespace


std::string SchemaEngine::sanitizeIdentifier(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_') {
            out.push_back(c);
        }
    }
    if (out.empty()) return "unnamed_identifier";
    if (std::isdigit(static_cast<unsigned char>(out.front()))) {
        out.insert(out.begin(), '_');
    }
    return out;
}

SchemaAnalysisReport SchemaEngine::analyzeDdl(std::string_view sql_ddl) {
    SchemaAnalysisReport report;

    const std::string content = stripSqlLineComments(sql_ddl);
    const std::string lower = toLower(content);

    struct PendingIndex {
        std::string table;
        std::vector<std::string> columns;
    };
    std::vector<PendingIndex> pending_indexes;

    std::size_t pos = 0;
    while (pos < content.size()) {
        const auto table_pos = findKeyword(lower, "create table", pos);
        const auto index_pos = findKeyword(lower, "create index", pos);
        const auto unique_pos = findKeyword(lower, "create unique index", pos);
        std::size_t next_index = index_pos;
        bool unique_index = false;
        if (unique_pos != std::string::npos && (next_index == std::string::npos || unique_pos < next_index)) {
            next_index = unique_pos;
            unique_index = true;
        }

        if (table_pos == std::string::npos && next_index == std::string::npos) break;

        const bool take_table = table_pos != std::string::npos &&
                                (next_index == std::string::npos || table_pos < next_index);
        if (take_table) {
            std::size_t i = table_pos + std::string("create table").size();
            while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
            if (lower.compare(i, 13, "if not exists") == 0) {
                i += 13;
            }
            SqlTable table;
            table.name = parseSqlName(content, i);
            while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
            if (i < content.size() && content[i] == '(') {
                ++i;
                const std::size_t body_start = i;
                int depth = 1;
                bool in_single = false;
                bool in_double = false;
                while (i < content.size() && depth > 0) {
                    const char c = content[i];
                    if (c == '\'' && !in_double) in_single = !in_single;
                    else if (c == '"' && !in_single) in_double = !in_double;
                    else if (!in_single && !in_double) {
                        if (c == '(') ++depth;
                        else if (c == ')') --depth;
                    }
                    ++i;
                }
                const std::size_t body_end = (depth == 0 && i > body_start) ? i - 1 : content.size();
                const std::string body = content.substr(body_start, body_end - body_start);
                for (const auto& item : splitSqlList(body)) {
                    parseTableItem(table, item);
                }
            }
            if (!table.name.empty()) {
                report.tables.push_back(std::move(table));
            }
            pos = i;
            continue;
        }

        std::size_t i = next_index + (unique_index ? std::string("create unique index").size()
                                                   : std::string("create index").size());
        while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
        if (lower.compare(i, 13, "if not exists") == 0) i += 13;
        (void)parseSqlName(content, i); // index name
        while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
        if (i + 2 <= lower.size() && lower.compare(i, 2, "on") == 0 &&
            (i + 2 == lower.size() || !isIdentChar(lower[i + 2]))) {
            i += 2;
            PendingIndex idx;
            idx.table = parseSqlName(content, i);
            while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
            if (i < content.size() && content[i] == '(') {
                ++i;
                const std::size_t cols_start = i;
                int depth = 1;
                while (i < content.size() && depth > 0) {
                    if (content[i] == '(') ++depth;
                    else if (content[i] == ')') --depth;
                    ++i;
                }
                const std::size_t cols_end = (depth == 0 && i > cols_start) ? i - 1 : content.size();
                idx.columns = splitSqlList(content.substr(cols_start, cols_end - cols_start));
            }
            pending_indexes.push_back(std::move(idx));
        }
        pos = std::max(i, next_index + 1);
    }

    for (const auto& idx : pending_indexes) {
        for (auto& tbl : report.tables) {
            if (tbl.name == idx.table) {
                for (const auto& col : idx.columns) {
                    tbl.indexed_columns.push_back(trim(col));
                }
            }
        }
    }

    // Evaluate normalization, constraints, naming, and index gaps
    for (const auto& tbl : report.tables) {
        bool has_pk = false;
        int numbered_cols = 0;
        std::unordered_set<std::string> indexed_set(tbl.indexed_columns.begin(), tbl.indexed_columns.end());

        if (hasUpperCase(tbl.name)) {
            report.findings.push_back({
                "WARNING", "NAMING", tbl.name,
                "Table name uses mixed case ('" + tbl.name + "').",
                "Standardize on lower_snake_case plural table names to avoid quoting traps."
            });
            report.normalization_score -= 4;
        }

        for (const auto& col : tbl.columns) {
            if (col.is_primary_key) has_pk = true;

            // Check 1NF repeating groups (e.g., phone1, phone2, tag_1, tag_2)
            if (!col.name.empty() && std::isdigit(static_cast<unsigned char>(col.name.back()))) {
                ++numbered_cols;
            }

            // Check floating-point money/price anti-pattern
            std::string lcol = toLower(col.name);
            std::string ltype = toLower(col.raw_type);
            if ((lcol.find("price") != std::string::npos || lcol.find("amount") != std::string::npos ||
                 lcol.find("total") != std::string::npos || lcol.find("balance") != std::string::npos) &&
                (ltype.find("float") != std::string::npos || ltype.find("double") != std::string::npos ||
                 ltype.find("real") != std::string::npos)) {
                report.findings.push_back({
                    "CRITICAL", "DATA_TYPE", tbl.name,
                    "Monetary column '" + col.name + "' uses imprecise IEEE-754 floating point ('" + col.raw_type + "').",
                    "Change '" + col.name + "' to NUMERIC(12, 2) or BIGINT integer cents."
                });
                report.normalization_score -= 12;
            }

            // Check unindexed foreign keys
            bool looks_like_fk = col.is_foreign_key ||
                                 (lcol.ends_with("_id") && !col.is_primary_key);
            if (looks_like_fk && indexed_set.find(col.name) == indexed_set.end()) {
                report.findings.push_back({
                    "CRITICAL", "INDEX_GAP", tbl.name,
                    "Foreign key '" + col.name + "' lacks a B-tree index (causes JOIN/DELETE table locks).",
                    "CREATE INDEX idx_" + toLower(tbl.name) + "_" + col.name + " ON " + tbl.name + "(" + col.name + ");"
                });
                report.recommended_indexes.push_back(
                    "CREATE INDEX idx_" + toLower(tbl.name) + "_" + col.name + " ON " + tbl.name + "(" + col.name + ");");
                report.normalization_score -= 10;
            }
        }

        if (!has_pk) {
            report.findings.push_back({
                "CRITICAL", "1NF", tbl.name,
                "Table '" + tbl.name + "' has no PRIMARY KEY constraint (violates 1NF entity identity).",
                "Add a surrogate BIGINT GENERATED ALWAYS AS IDENTITY or UUID PRIMARY KEY."
            });
            report.normalization_score -= 15;
        }

        if (numbered_cols >= 2) {
            report.findings.push_back({
                "WARNING", "1NF", tbl.name,
                "Detected numbered repeating column attributes in '" + tbl.name + "' (violates 1NF atomicity).",
                "Extract repeating numbered columns into a normalized child junction table."
            });
            report.normalization_score -= 10;
        }
    }

    report.normalization_score = std::clamp(report.normalization_score, 0, 100);

    // Build Mermaid ERD
    std::ostringstream erd;
    erd << "erDiagram\n";
    for (const auto& tbl : report.tables) {
        for (const auto& col : tbl.columns) {
            if (col.is_foreign_key && !col.fk_target_table.empty()) {
                erd << "    " << col.fk_target_table << " ||--o{ " << tbl.name
                    << " : \"" << col.name << "\"\n";
            }
        }
    }
    for (const auto& tbl : report.tables) {
        erd << "    " << tbl.name << " {\n";
        for (const auto& col : tbl.columns) {
            std::string badge = col.is_primary_key ? " PK" : (col.is_foreign_key ? " FK" : "");
            erd << "        " << col.raw_type << " " << col.name << badge << "\n";
        }
        erd << "    }\n";
    }
    report.mermaid_erd = erd.str();
    return report;
}

MigrationPlan SchemaEngine::generateZeroDowntimeMigration(const std::string& raw_table_name,
                                                          const std::string& raw_old_column,
                                                          const std::string& raw_new_column,
                                                          const std::string& raw_new_type,
                                                          const std::string& backfill_expr) {
    const std::string table_name = sanitizeIdentifier(raw_table_name);
    const std::string old_column = sanitizeIdentifier(raw_old_column);
    const std::string new_column = sanitizeIdentifier(raw_new_column);
    std::string new_type;
    for (char c : raw_new_type) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '(' || c == ')' || c == ',' || c == ' ') {
            new_type.push_back(c);
        }
    }
    if (new_type.empty()) new_type = "BIGINT";
    const std::string safe_backfill = sanitizeSqlExpression(backfill_expr);
    MigrationPlan plan;
    plan.phase1_expand_sql =
        "-- PHASE 1 (EXPAND): Add nullable column without table rewrite lock\n"
        "ALTER TABLE " + table_name + " ADD COLUMN " + new_column + " " + new_type + ";\n"
        "CREATE INDEX CONCURRENTLY IF NOT EXISTS idx_" + table_name + "_" + new_column +
        " ON " + table_name + "(" + new_column + ");";

    plan.phase2_backfill_sql =
        "-- PHASE 2 (BACKFILL): Batched 5,000-row update to avoid long-held row locks\n"
        "UPDATE " + table_name + " SET " + new_column + " = " + safe_backfill + "\n"
        "WHERE id IN (SELECT id FROM " + table_name + " WHERE " + new_column + " IS NULL LIMIT 5000);";

    plan.phase3_transition_note =
        "PHASE 3 (TRANSITION): Deploy application dual-write + cutover reads from '" +
        old_column + "' to '" + new_column + "'. Verify pg_stat_activity shows zero reads on '" + old_column + "'.";

    plan.phase4_contract_sql =
        "-- PHASE 4 (CONTRACT): Enforce NOT NULL via NOT VALID check constraint then drop legacy column\n"
        "ALTER TABLE " + table_name + " ADD CONSTRAINT chk_" + new_column + "_not_null CHECK (" +
        new_column + " IS NOT NULL) NOT VALID;\n"
        "ALTER TABLE " + table_name + " VALIDATE CONSTRAINT chk_" + new_column + "_not_null;\n"
        "ALTER TABLE " + table_name + " DROP COLUMN " + old_column + ";";

    plan.rollback_down_sql =
        "-- ROLLBACK (DOWN.SQL): Safe reversal prior to Phase 4 contract step\n"
        "DROP INDEX CONCURRENTLY IF EXISTS idx_" + table_name + "_" + new_column + ";\n"
        "ALTER TABLE " + table_name + " DROP COLUMN IF EXISTS " + new_column + ";";

    return plan;
}

} // namespace velox
