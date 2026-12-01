// firebird_execute(alias, sql [, source := '<duckdb query>',
//                  commit_every := N, count_rows := true]):
// runs a statement that returns no rows on an ATTACH opened with
// (TYPE firebird, READ_WRITE), inside the DuckDB transaction's Firebird
// write transaction.
//
// The write transaction starts on the first write of the DuckDB transaction,
// on a connection of the ATTACH's write pool (never the read pool), and is
// committed or rolled back with the DuckDB transaction: one Firebird
// transaction per statement in autocommit, one per BEGIN ... COMMIT.
//
// With `source`, the statement is prepared once and executed once per row
// of the DuckDB query, with the row's columns as its `?` parameters (column
// i -> parameter i), encoded by FirebirdParamEncoder. commit_every = N
// commits every N executions (those rows stay committed if a later row
// fails); 0 (default) commits with the DuckDB transaction.
//
// Returns one row: rows_affected (inserted + updated + deleted, as Firebird
// reports them; NULL with count_rows := false) and executions.

#include <algorithm>
#include <cctype>
#include <chrono>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/database_modification_type.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#ifdef FIREBIRD_DUCKDB_V2
#include "duckdb/main/query_result_stream.hpp"
#endif
#include "duckdb/planner/binder.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#ifdef FIREBIRD_DUCKDB_V2
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#endif

#include "firebird_batch.hpp"
#include "firebird_cancel.hpp"
#include "firebird_client.hpp"
#include "firebird_observability.hpp"
#include "firebird_param_encoder.hpp"
#include "firebird_query_function.hpp"

namespace duckdb {

namespace {

constexpr const char *kFunctionName = "firebird_execute";

struct FirebirdExecuteBindData : public TableFunctionData {
    std::string alias;
    std::string sql;
    // The SQL as the query log and error messages show it, and the
    // password literals it hides (see RedactPasswords).
    std::string logged_sql;
    std::vector<std::string> secrets;
    // Passwords written without quotes, hidden as whole words.
    std::vector<std::string> secret_words;
    FirebirdAttachHandle attach;
    int64_t lock_timeout_s = 10;
    // DuckDB 2.0: the call is the whole statement (the plan is the call, or
    // a choice of its columns). Set by the optimizer hook, MarkWholeStatement.
    bool whole_statement = false;
    bool has_source = false;
    std::string source;
    vector<LogicalType> source_types;
    int64_t commit_every = 0;
    bool count_rows = true;
    // Rows per Firebird 4+ batch (IBatch); 0 = one execution per row.
    int64_t batch_size = 0;
};

struct FirebirdExecuteGlobalState : public GlobalTableFunctionState {
    bool done = false;
};

void CheckWritable(const FirebirdAttachHandle &attach, const std::string &alias) {
    if (attach.read_only) {
        throw BinderException("%s: ATTACH '%s' is READ_ONLY", kFunctionName, alias);
    }
    if (!attach.write_enabled) {
        throw BinderException("%s: ATTACH '%s' does not allow writes. Attach it with "
                              "(TYPE firebird, READ_WRITE) to write to Firebird.",
                              kFunctionName, alias);
    }
}

// The first words of a statement, upper-cased, after leading spaces and
// comments (at most `count`).
std::vector<std::string> LeadingWords(const std::string &sql, size_t count) {
    std::vector<std::string> words;
    size_t i = 0;
    while (i < sql.size() && words.size() < count) {
        const unsigned char c = static_cast<unsigned char>(sql[i]);
        if (std::isspace(c)) {
            ++i;
        } else if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            while (i < sql.size() && sql[i] != '\n') {
                ++i;
            }
        } else if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
            const auto end = sql.find("*/", i + 2);
            i = end == std::string::npos ? sql.size() : end + 2;
        } else if (std::isalpha(c)) {
            const size_t start = i;
            while (i < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_')) {
                ++i;
            }
            words.push_back(StringUtil::Upper(sql.substr(start, i - start)));
        } else {
            break;
        }
    }
    return words;
}

// Session statements change the attachment, not the data. The write
// connection goes back to the pool when the DuckDB transaction ends and
// serves later writes of other DuckDB connections, which would inherit the
// change (a role, a time zone, an idle timeout that makes the server close
// it), so they are refused like transaction control.
void CheckSessionStatement(const std::string &sql) {
    const auto w = LeadingWords(sql, 3);
    std::string what;
    if (w.size() >= 2 && w[0] == "ALTER" && w[1] == "SESSION") {
        what = "ALTER SESSION";
    } else if (w.size() >= 2 && w[0] == "SET") {
        static const char *const kOneWord[] = {"ROLE", "BIND", "DECFLOAT", "SESSION", "OPTIMIZE", "SEARCH_PATH"};
        static const char *const kTwoWords[][2] = {{"TRUSTED", "ROLE"}, {"TIME", "ZONE"}, {"STATEMENT", "TIMEOUT"}};
        for (auto *word : kOneWord) {
            if (w[1] == word) {
                what = "SET " + w[1];
            }
        }
        for (auto &pair : kTwoWords) {
            if (w[1] == pair[0] && w.size() >= 3 && w[2] == pair[1]) {
                what = "SET " + w[1] + " " + w[2];
            }
        }
    }
    if (!what.empty()) {
        throw BinderException("%s: %s is refused: it changes the session of the write connection, which goes back "
                              "to the ATTACH's pool and would keep the change for later writes",
                              kFunctionName, what);
    }
}

// A string literal of a statement: its span in the SQL (quotes included)
// and its text, with '' undone.
struct SqlLiteral {
    size_t begin;
    size_t end;
    std::string text;
    // A password written without quotes, not a literal (false when not
    // given). text is what the log hides; tokens are what an error can quote
    // of it, hidden there as whole words.
    bool bare;
    std::vector<std::string> tokens;
};

// A byte of a word: ASCII letters, digits, _ and $, and every byte of a
// non-ASCII character (Firebird quotes one such character whole).
bool IsSqlWordChar(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_' || c == '$' || u >= 0x80;
}

// From i, past blanks and -- / block comments.
size_t SkipBlanksAndComments(const std::string &sql, size_t i) {
    const size_t n = sql.size();
    while (i < n) {
        if (std::isspace(static_cast<unsigned char>(sql[i]))) {
            ++i;
        } else if (sql[i] == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') {
                ++i;
            }
        } else if (sql[i] == '/' && i + 1 < n && sql[i + 1] == '*') {
            const auto close = sql.find("*/", i + 2);
            i = close == std::string::npos ? n : close + 2;
        } else {
            break;
        }
    }
    return i;
}

// Keywords that can follow a column named PASSWORD: a predicate, a clause,
// or a column definition. Such a word after PASSWORD is not a password.
bool IsColumnFollower(const std::string &word) {
    static const char *const kWords[] = {
        "AND", "AS", "ASC", "ASCENDING", "BETWEEN", "BIGINT", "BINARY", "BLOB", "BOOLEAN", "CHAR",
        "CHARACTER", "CHECK", "COLLATE", "COMPUTED", "CONSTRAINT", "CONTAINING", "CROSS", "DATE",
        "DECFLOAT", "DECIMAL", "DEFAULT", "DESC", "DESCENDING", "DO", "DOUBLE", "DROP", "ELSE", "END",
        "ESCAPE", "FETCH", "FLOAT", "FOR", "FROM", "FULL", "GENERATED", "GROUP", "HAVING", "IDENTITY",
        "IN", "INNER", "INT", "INT128", "INTEGER", "INTO", "IS", "JOIN", "LEFT", "LIKE", "MATCHING",
        "NATIONAL", "NATURAL", "NCHAR", "NOT", "NULL", "NULLS", "NUMERIC", "OFFSET", "ON", "OR",
        "ORDER", "PLAN", "POSITION", "PRIMARY", "REAL", "REFERENCES", "RESTART", "RETURNING", "RIGHT",
        "ROWS", "SET", "SIMILAR", "SMALLINT", "STARTING", "THEN", "TIME", "TIMESTAMP", "TO", "TYPE",
        "UNION", "UNIQUE", "USING", "VARBINARY", "VARCHAR", "WHEN", "WHERE", "WINDOW"};
    for (auto *w : kWords) {
        if (StringUtil::CIEquals(word, w)) {
            return true;
        }
    }
    return false;
}

// The word at i (after blanks and comments), upper case; empty if none.
std::string NextSqlWord(const std::string &sql, size_t &i) {
    i = SkipBlanksAndComments(sql, i);
    const size_t start = i;
    while (i < sql.size() && IsSqlWordChar(sql[i])) {
        ++i;
    }
    return StringUtil::Upper(sql.substr(start, i - start));
}

// Whether the word after PASSWORD in this statement is always the password:
// CREATE [OR ALTER] USER, ALTER [CURRENT] USER, RECREATE USER, CREATE
// DATABASE. Elsewhere PASSWORD can be a column.
bool IsPasswordStatement(const std::string &sql) {
    size_t i = 0;
    auto first = NextSqlWord(sql, i);
    auto second = NextSqlWord(sql, i);
    if (first == "CREATE" && second == "OR") {
        if (NextSqlWord(sql, i) != "ALTER") {
            return false;
        }
        second = NextSqlWord(sql, i);
    } else if (first == "ALTER" && second == "CURRENT") {
        second = NextSqlWord(sql, i);
    }
    if (first == "CREATE" || first == "ALTER" || first == "RECREATE") {
        return second == "USER" || (first == "CREATE" && second == "DATABASE");
    }
    return false;
}

// Where a password written without quotes ends, for the log: the whole run up
// to a blank, ';', a quote or a comment, whatever its first character; a
// "..." token with its quotes.
size_t BarePasswordEnd(const std::string &sql, size_t j) {
    const size_t n = sql.size();
    size_t k = j;
    if (sql[j] == '"') {
        for (++k; k < n; ++k) {
            if (sql[k] == '"') {
                if (k + 1 < n && sql[k + 1] == '"') {
                    ++k;
                    continue;
                }
                return k + 1;
            }
        }
        return n;
    }
    while (k < n && !std::isspace(static_cast<unsigned char>(sql[k])) && sql[k] != ';' && sql[k] != '\'' &&
           sql[k] != '"' && sql.compare(k, 2, "--") != 0 && sql.compare(k, 2, "/*") != 0) {
        ++k;
    }
    return k;
}

// What an error can quote of a password written without quotes, at j..k: the
// run itself, and every token Firebird's lexer reads in it. A user statement
// fails at the first one ("Token unknown"); in EXECUTE STATEMENT, PASSWORD
// takes an expression, which can fail at any later one ("Column unknown").
// Tokens: a number as Firebird reads it (0xAB; 12, 12.5, .5, 12.e3, 1E+5),
// a run of ASCII identifier characters starting with a letter or '_', a
// '$' (no identifier starts with it), one non-ASCII character (also its
// first byte alone), the "..." token and its text.
std::vector<std::string> BarePasswordTokens(const std::string &sql, size_t j, size_t k) {
    std::vector<std::string> tokens {sql.substr(j, k - j)};
    if (sql[j] == '"') {
        if (k - j > 2) {
            tokens.push_back(sql.substr(j + 1, k - j - 2));
        }
        return tokens;
    }
    auto ascii_word = [](unsigned char c) { return c < 0x80 && IsSqlWordChar(static_cast<char>(c)); };
    auto digit = [&](size_t at) { return at < k && std::isdigit(static_cast<unsigned char>(sql[at])); };
    size_t e = j;
    while (e < k) {
        const auto u = static_cast<unsigned char>(sql[e]);
        const size_t start = e;
        if (u == '0' && e + 2 < k && (sql[e + 1] == 'x' || sql[e + 1] == 'X') &&
            std::isxdigit(static_cast<unsigned char>(sql[e + 2]))) {
            for (e += 2; e < k && std::isxdigit(static_cast<unsigned char>(sql[e])); ++e) {
            }
        } else if (digit(e) || (u == '.' && digit(e + 1))) {
            while (digit(e)) {
                ++e;
            }
            if (e < k && sql[e] == '.') {
                for (++e; digit(e); ++e) {
                }
            }
            // An exponent only with its digits: 1e5, 1E+5 (1ex is 1 and ex).
            if (e < k && (sql[e] == 'e' || sql[e] == 'E')) {
                size_t x = e + 1;
                if (x < k && (sql[x] == '+' || sql[x] == '-')) {
                    ++x;
                }
                if (digit(x)) {
                    for (e = x; digit(e); ++e) {
                    }
                }
            }
        } else if (u == '$') {
            ++e;
        } else if (ascii_word(u)) {
            while (e < k && ascii_word(static_cast<unsigned char>(sql[e]))) {
                ++e;
            }
        } else if (u >= 0xC0) {
            tokens.push_back(sql.substr(e, 1));
            for (++e; e < k && (static_cast<unsigned char>(sql[e]) & 0xC0) == 0x80; ++e) {
            }
        } else {
            ++e;
            continue;
        }
        if (e - start < k - j) {
            tokens.push_back(sql.substr(start, e - start));
        }
    }
    return tokens;
}

// Reads a statement the way Firebird's lexer does for what matters here:
// comments, quoted identifiers, '...' and q'...' literals. Returns the
// literals, and in password_word whether the word PASSWORD appears outside
// them. A password written without quotes after that word is returned too,
// marked bare.
std::vector<SqlLiteral> ScanSqlLiterals(const std::string &sql, bool &password_word) {
    std::vector<SqlLiteral> out;
    password_word = false;
    const size_t n = sql.size();
    // In a user or database statement, and after EXECUTE STATEMENT (until
    // the next ';': its options come in any order, AS USER can be left out),
    // what follows PASSWORD is the password.
    const bool password_statement = IsPasswordStatement(sql);
    bool exec_statement = false;
    std::string previous_word;
    size_t i = 0;
    while (i < n) {
        const char c = sql[i];
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') {
                ++i;
            }
        } else if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            const auto close = sql.find("*/", i + 2);
            i = close == std::string::npos ? n : close + 2;
        } else if (c == '"') {
            for (++i; i < n; ++i) {
                if (sql[i] == '"') {
                    if (i + 1 < n && sql[i + 1] == '"') {
                        ++i;
                        continue;
                    }
                    ++i;
                    break;
                }
            }
        } else if ((c == 'q' || c == 'Q') && i + 2 < n && sql[i + 1] == '\'' &&
                   (i == 0 || !IsSqlWordChar(sql[i - 1]))) {
            // q'<x>...<x>', with (), [], {} or <> as pairs.
            const char open = sql[i + 2];
            const char close = open == '(' ? ')' : open == '[' ? ']' : open == '{' ? '}' : open == '<' ? '>' : open;
            size_t j = i + 3;
            while (j < n && !(sql[j] == close && j + 1 < n && sql[j + 1] == '\'')) {
                ++j;
            }
            const size_t end = j < n ? j + 2 : n;
            out.push_back({i, end, sql.substr(i + 3, (j < n ? j : n) - (i + 3))});
            i = end;
        } else if (c == '\'') {
            std::string text;
            size_t j = i + 1;
            while (j < n) {
                if (sql[j] == '\'') {
                    if (j + 1 < n && sql[j + 1] == '\'') {
                        text += '\'';
                        j += 2;
                        continue;
                    }
                    break;
                }
                text += sql[j++];
            }
            const size_t end = j < n ? j + 1 : n;
            out.push_back({i, end, text});
            i = end;
        } else if (IsSqlWordChar(c)) {
            const size_t start = i;
            while (i < n && IsSqlWordChar(sql[i])) {
                ++i;
            }
            const auto word = StringUtil::Upper(sql.substr(start, i - start));
            if (word == "STATEMENT" && previous_word == "EXECUTE") {
                exec_statement = true;
            }
            previous_word = word;
            if (word == "PASSWORD") {
                password_word = true;
                // A password written without quotes (PASSWORD masterkey) is
                // no literal, but a parse error quotes it ("Token unknown"),
                // and a prepare error the statement. Past blanks and
                // comments, a quote starts a literal (read below). In a user
                // or database statement, whatever comes next is the
                // password. Elsewhere PASSWORD can be a column: only a word
                // is, unless it is a keyword that follows a column
                // (WHERE PASSWORD IS NULL, PASSWORD VARCHAR(20)).
                size_t j = SkipBlanksAndComments(sql, i);
                const bool quoted = j < n && (sql[j] == '\'' ||
                                              ((sql[j] == 'q' || sql[j] == 'Q') && j + 1 < n && sql[j + 1] == '\''));
                if (j < n && !quoted && sql[j] != ';') {
                    const bool always = password_statement || exec_statement;
                    size_t w = j;
                    while (w < n && IsSqlWordChar(sql[w])) {
                        ++w;
                    }
                    if (always || (w > j && !IsColumnFollower(sql.substr(j, w - j)))) {
                        const size_t k = BarePasswordEnd(sql, j);
                        out.push_back({j, k, sql.substr(j, k - j), true, BarePasswordTokens(sql, j, k)});
                        i = k;
                    } else {
                        i = w;
                    }
                }
            }
        } else {
            if (c == ';') {
                exec_statement = false;
            }
            if (!std::isspace(static_cast<unsigned char>(c))) {
                previous_word.clear();
            }
            ++i;
        }
    }
    return out;
}

// The SQL as the query log and error messages show it. When the statement
// mentions PASSWORD anywhere, also inside a literal (an EXECUTE STATEMENT
// of a CREATE USER), every string literal becomes '***': a password can sit
// in any of them, nested or not. secrets gets what an error message could
// quote: each literal as written (quotes included), its text when at least
// 4 characters long (a nested statement), and the literals of a nested
// statement that mentions PASSWORD; longest first. words gets each password
// written without quotes, which an error hides only as a whole word.
std::string RedactPasswords(const std::string &sql, std::vector<std::string> &secrets,
                            std::vector<std::string> &words) {
    bool password_word;
    const auto literals = ScanSqlLiterals(sql, password_word);
    bool mentioned = password_word;
    for (auto &literal : literals) {
        if (StringUtil::Contains(StringUtil::Upper(literal.text), "PASSWORD")) {
            mentioned = true;
        }
    }
    if (!mentioned) {
        return sql;
    }
    std::string out;
    size_t last = 0;
    for (auto &literal : literals) {
        out.append(sql, last, literal.begin - last);
        out += "'***'";
        last = literal.end;
        if (literal.bare) {
            for (auto &token : literal.tokens) {
                words.push_back(token);
            }
            if (literal.text.size() >= 4) {
                secrets.push_back(literal.text);
            }
            continue;
        }
        if (!literal.text.empty()) {
            secrets.push_back(sql.substr(literal.begin, literal.end - literal.begin));
        }
        if (literal.text.size() >= 4) {
            secrets.push_back(literal.text);
        }
        if (StringUtil::Contains(StringUtil::Upper(literal.text), "PASSWORD")) {
            RedactPasswords(literal.text, secrets, words);
        }
    }
    out.append(sql, last, std::string::npos);
    std::sort(secrets.begin(), secrets.end(),
              [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
    return out;
}

// An error message with the SQL and its literals hidden (see RedactPasswords).
std::string RedactMessage(const std::string &message, const FirebirdExecuteBindData &bind) {
    std::string out = StringUtil::Replace(message, bind.sql, bind.logged_sql);
    for (auto &secret : bind.secrets) {
        out = StringUtil::Replace(out, secret, "***");
    }
    // In any case: Firebird quotes an identifier upper case ("Column unknown").
    for (auto &word : bind.secret_words) {
        if (word.empty()) {
            continue;
        }
        const auto upper = StringUtil::Upper(out);
        const auto upper_word = StringUtil::Upper(word);
        std::string replaced;
        size_t pos = 0;
        for (auto at = upper.find(upper_word); at != std::string::npos; at = upper.find(upper_word, at + word.size())) {
            // A boundary is needed only where the word itself starts or ends
            // with a word character ("=ab" after "PASSWORD" is still hidden).
            const bool starts = at == 0 || !IsSqlWordChar(word.front()) || !IsSqlWordChar(out[at - 1]);
            const bool ends = at + word.size() == out.size() || !IsSqlWordChar(word.back()) ||
                              !IsSqlWordChar(out[at + word.size()]);
            if (starts && ends) {
                replaced.append(out, pos, at - pos);
                replaced += "***";
                pos = at + word.size();
            }
        }
        replaced.append(out, pos, std::string::npos);
        out = std::move(replaced);
    }
    return out;
}

// Transaction control belongs to DuckDB. A statement that returns rows
// (SELECT, a selectable procedure, EXECUTE BLOCK with SUSPEND) is accepted
// only without a source: it runs, its rows are read and discarded (so a
// selectable procedure's side effects happen, as in isql), and
// rows_affected is NULL. Returns whether the statement returns rows.
bool CheckStatementType(FirebirdStatement &stmt, bool allow_rows) {
    const int type = stmt.StatementType();
    const bool returns_rows = type == isc_info_sql_stmt_select || type == isc_info_sql_stmt_select_for_upd;
    if (returns_rows && !allow_rows) {
        throw InvalidInputException("%s: with source, the statement must not return rows (this one does); "
                                    "use firebird_query() to read",
                                    kFunctionName);
    }
    if (type == isc_info_sql_stmt_start_trans || type == isc_info_sql_stmt_commit ||
        type == isc_info_sql_stmt_rollback) {
        throw InvalidInputException("%s: transactions follow the DuckDB transaction; use BEGIN, COMMIT "
                                    "and ROLLBACK in DuckDB instead of SET TRANSACTION, COMMIT or "
                                    "ROLLBACK in the statement",
                                    kFunctionName);
    }
    return returns_rows;
}

#ifdef FIREBIRD_DUCKDB_V2
// DuckDB 2.0 fills an omitted keyword-only parameter with NULL, so its value
// alone can't tell `source := NULL` from no source. The call as written still
// names its arguments (the binder moves out their expressions, not their
// names), so this reads whether the caller wrote `name := ...`.
bool CallNamesArgument(const TableFunctionBindInput &input, const char *name) {
    if (!input.ref.function || input.ref.function->GetExpressionClass() != ExpressionClass::FUNCTION) {
        return false;
    }
    for (auto &argument : input.ref.function->Cast<FunctionExpression>().GetArguments()) {
        if (argument.HasName() && argument.GetName() == name) {
            return true;
        }
    }
    return false;
}
#endif

unique_ptr<FunctionData> FirebirdExecuteBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                                             vector<Identifier> &names) {
#else
                                             vector<string> &names) {
#endif
    if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
        throw BinderException("%s(alias, sql) requires two non-NULL arguments", kFunctionName);
    }
    auto bind = make_uniq<FirebirdExecuteBindData>();
    bool explicit_batch = false;
    bind->alias = input.inputs[0].ToString();
    bind->sql = input.inputs[1].ToString();
    bind->logged_sql = RedactPasswords(bind->sql, bind->secrets, bind->secret_words);
    for (auto &kv : input.named_parameters) {
#ifdef FIREBIRD_DUCKDB_V2
        if (kv.second.IsNull()) {
            // An explicit `source := NULL` is refused, as on 1.5; an omitted
            // source arrives as NULL too, and means no source.
            if (kv.first == "source" && CallNamesArgument(input, "source")) {
                throw BinderException("%s: source must not be NULL", kFunctionName);
            }
            continue;  // v2.0 fills omitted keyword-only parameters with NULL
        }
#endif
        if (kv.first == "source") {
            if (kv.second.IsNull()) {
                throw BinderException("%s: source must not be NULL", kFunctionName);
            }
            bind->has_source = true;
            bind->source = kv.second.ToString();
        } else if (kv.first == "commit_every") {
            bind->commit_every = kv.second.IsNull() ? 0 : kv.second.GetValue<int64_t>();
            if (bind->commit_every < 0) {
                throw BinderException("%s: commit_every must be >= 0 (0 = commit with the DuckDB "
                                      "transaction)",
                                      kFunctionName);
            }
        } else if (kv.first == "count_rows") {
            bind->count_rows = kv.second.IsNull() || kv.second.GetValue<bool>();
        } else if (kv.first == "batch_size") {
            // NULL = not given (DuckDB 2.0 drops NULL named parameters itself).
            if (!kv.second.IsNull()) {
                bind->batch_size = kv.second.GetValue<int64_t>();
                explicit_batch = true;
            }
        }
    }
    bind->attach = GetFirebirdAttachHandle(context, bind->alias, kFunctionName);
    // Run the whole statement before the client sees its result, as DuckDB
    // does for INSERT. A streamed result commits only once it is fully read:
    // a client that read the one row with fetchone() and closed the
    // connection rolled every write back without an error. DuckDB 1.5
    // materializes the result with this output type; DuckDB 2.0 has none and
    // is handled in the function (see the autocommit commit there).
    // Registering the write marks the statement as a write on both.
    if (input.binder) {
        auto &properties = input.binder->GetStatementProperties();
#ifndef FIREBIRD_DUCKDB_V2
        properties.output_type = QueryResultOutputType::FORCE_MATERIALIZED;
#endif
        if (!bind->attach.read_only && bind->attach.write_enabled) {
            properties.RegisterDBModify(*bind->attach.catalog, context,
                                        DatabaseModificationType(DatabaseModificationType::INSERT_DATA |
                                                                 DatabaseModificationType::UPDATE_DATA |
                                                                 DatabaseModificationType::DELETE_DATA));
        }
    }
    CheckWritable(bind->attach, bind->alias);
    CheckSessionStatement(bind->sql);
    // A CREATE DATABASE runs once, without an attachment; a source would
    // prepare it, and a prepare error quotes the statement and its password.
    if (bind->has_source && IsCreateDatabaseStatement(bind->sql)) {
        throw BinderException("%s: CREATE DATABASE takes no source", kFunctionName);
    }
    // It runs once: a batch_size given for it, 0 included, has no meaning.
    if (explicit_batch && IsCreateDatabaseStatement(bind->sql)) {
        throw BinderException("%s: CREATE DATABASE takes no batch_size", kFunctionName);
    }
    if (!explicit_batch) {
        Value v;
        if (context.TryGetCurrentSetting("firebird_write_batch_size", v) && !v.IsNull()) {
            bind->batch_size = v.GetValue<int64_t>();
        }
    }
    if (bind->batch_size < 0) {
        throw BinderException("%s: batch_size must be >= 0 (0 = one execution per row)", kFunctionName);
    }
    if (bind->commit_every > 0 && !bind->has_source) {
        throw BinderException("%s: commit_every needs source := '<query>'", kFunctionName);
    }

    Value timeout;
    if (context.TryGetCurrentSetting("firebird_write_lock_timeout", timeout) && !timeout.IsNull()) {
        bind->lock_timeout_s = timeout.GetValue<int64_t>();
    }
    if (bind->lock_timeout_s < 0 || bind->lock_timeout_s > 32767) {
        throw BinderException("firebird_write_lock_timeout must be 0 (no wait) to 32767 seconds, got %lld",
                              static_cast<long long>(bind->lock_timeout_s));
    }

    if (bind->has_source) {
        // The source's columns, without running it.
        Connection con(*context.db);
        auto prepared = con.Prepare(bind->source);
        if (prepared->HasError()) {
            throw BinderException("%s: the source query does not prepare: %s", kFunctionName,
                                  prepared->GetError());
        }
        bind->source_types = prepared->GetTypes();
        // The statement's parameters, on a read connection (prepare only).
        idx_t param_count = 0;
        {
            auto conn = bind->attach.pool->Acquire();
            try {
                FirebirdStatement stmt(*conn, bind->sql, FirebirdStatement::PrepareOnlyTag {});
                CheckStatementType(stmt, false);
                param_count = stmt.DescribeInput().size();
            } catch (std::exception &ex) {
                bind->attach.pool->Release(std::move(conn));
                // A prepare error quotes the statement: hide its literals too.
                if (bind->logged_sql != bind->sql) {
                    ErrorData error(ex);
                    ErrorData(error.Type(), RedactMessage(error.RawMessage(), *bind)).Throw();
                }
                throw;
            }
            bind->attach.pool->Release(std::move(conn));
        }
        if (param_count != bind->source_types.size()) {
            throw BinderException("%s: the statement has %llu parameter(s) (?) but the source query "
                                  "returns %llu column(s); they are matched by position",
                                  kFunctionName, static_cast<unsigned long long>(param_count),
                                  static_cast<unsigned long long>(bind->source_types.size()));
        }
    }

    return_types = {LogicalType::BIGINT, LogicalType::BIGINT};
#ifdef FIREBIRD_DUCKDB_V2
    names = {Identifier("rows_affected"), Identifier("executions")};
#else
    names = {"rows_affected", "executions"};
#endif
    return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> FirebirdExecuteInitGlobal(ClientContext &, TableFunctionInitInput &) {
    return make_uniq<FirebirdExecuteGlobalState>();
}

void FirebirdExecuteFunction(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
    auto &bind = data.bind_data->Cast<FirebirdExecuteBindData>();
    auto &state = data.global_state->Cast<FirebirdExecuteGlobalState>();
    if (state.done) {
        output.SetCardinality(0);
        return;
    }
    state.done = true;

#ifdef FIREBIRD_DUCKDB_V2
    // In autocommit the call commits its write before returning its row
    // (see below), so nothing after it in the same statement could roll it
    // back. Only a call that is the whole statement can do that and stay
    // all or nothing; anything else is refused before it writes. The one
    // exception: while an INSERT into a table of the same ATTACH is open in
    // the statement, the write connection is pinned (see OpenFirebirdInsert),
    // so the call doesn't commit and its write commits with the INSERT's
    // statement. The check is per ATTACH, not per INSERT: any call on that
    // ATTACH in the statement, feeding the INSERT or not, shares the write
    // transaction and commits with it, so the statement stays all or
    // nothing.
    if (context.transaction.IsAutoCommit() && !bind.whole_statement &&
        !FirebirdWritesPinned(context, *bind.attach.catalog)) {
        throw InvalidInputException(
            "%s: on DuckDB 2.0, in autocommit, firebird_execute must be the whole statement "
            "(SELECT * FROM firebird_execute(...)): it commits as soon as it runs, so the rest of the "
            "statement could not roll it back. Run it between BEGIN and COMMIT to combine it with other work.",
            kFunctionName);
    }
#endif

    // commit_every commits the transaction's write connection, so inside
    // BEGIN ... COMMIT it would also commit the earlier writes of the DuckDB
    // transaction, which a ROLLBACK could then no longer undo.
    if (bind.commit_every > 0 && !context.transaction.IsAutoCommit()) {
        throw InvalidInputException("%s: commit_every needs autocommit; inside BEGIN ... COMMIT its commits would "
                                    "also commit the transaction's earlier writes",
                                    kFunctionName);
    }
    // Inside an INSERT into the same ATTACH (INSERT ... SELECT ... FROM
    // firebird_execute(...)), the INSERT's rows share the write transaction.
    if (bind.commit_every > 0 && FirebirdWritesPinned(context, *bind.attach.catalog)) {
        throw InvalidInputException("%s: commit_every can't run inside an INSERT into the same ATTACH: its "
                                    "commits would also commit the INSERT's rows",
                                    kFunctionName);
    }

    // A DuckDB transaction writes to one attached database at most; this
    // also makes a READ ONLY DuckDB transaction refuse the write.
    auto &db = bind.attach.catalog->GetAttached();
    MetaTransaction::Get(context).ModifyDatabase(
        db, DatabaseModificationType(DatabaseModificationType::INSERT_DATA | DatabaseModificationType::UPDATE_DATA |
                                     DatabaseModificationType::DELETE_DATA));

    int64_t rows_affected = 0;
    int64_t executions = 0;
    bool rows_unknown = !bind.count_rows;
    std::string write_mode = "row";
    // (The bind refuses one with a source.)
    const bool create_db = IsCreateDatabaseStatement(bind.sql);
    // A CREATE DATABASE statement carries a password: never log it.
    RecordFirebirdWrite(context, create_db ? "CREATE DATABASE <statement not logged>" : bind.logged_sql, "execute", "",
                        -1);
    auto obs = GetObservabilityState(context);
    const auto t0 = std::chrono::steady_clock::now();
    // A DuckDB interrupt cancels the Firebird request the call waits on (see
    // FirebirdCancelGuard); reset before the early commit, which may release
    // the connection. GetFirebirdWriteConnection (which may start the write
    // transaction) runs before the guard: starting a transaction doesn't
    // wait on locks.
    std::unique_ptr<FirebirdCancelGuard> cancel;
    try {
        // One write at a time on the DuckDB transaction's write connection:
        // two calls in one statement (UNION ALL, ...) can run in parallel
        // pipelines, and they wait for each other here. Held through the
        // commit below.
        auto writes = LockFirebirdWrites(context, *bind.attach.catalog);
        // Each branch frees its statement at its end, before the commit
        // below hands its connection back to the write pool (which may close it).
        if (create_db) {
            // Creates another database; this ATTACH's transaction is not involved.
            if (bind.batch_size > 0) {
                // From SET firebird_write_batch_size (batch_size := is refused).
                obs->SetWriteNote("batch: CREATE DATABASE runs once, without an attachment");
            }
            FirebirdCreateDatabase(bind.sql, bind.attach.dialect);
            executions = 1;
        } else if (!bind.has_source) {
            auto &conn = GetFirebirdWriteConnection(context, *bind.attach.catalog, bind.lock_timeout_s);
            cancel = make_uniq<FirebirdCancelGuard>(context, &conn);
            FirebirdStatement stmt(conn, bind.sql, FirebirdStatement::PrepareOnlyTag {});
            const bool returns_rows = CheckStatementType(stmt, true);
            const bool is_ddl = stmt.StatementType() == isc_info_sql_stmt_ddl;
            if (is_ddl) {
                // Idle connections of this ATTACH would hold the tables they
                // used ("object ... is in use" on DROP / ALTER).
                ReleaseFirebirdIdleConnections(*bind.attach.catalog);
            }
            const auto params = stmt.DescribeInput().size();
            if (params > 0) {
                throw InvalidInputException("%s: the statement has %llu parameter(s) (?); pass their values with "
                                            "source := '<query>'",
                                            kFunctionName, static_cast<unsigned long long>(params));
            }
            if (returns_rows) {
                stmt.ExecuteCursor(bind.sql);
                while (stmt.Fetch()) {
                }
                rows_unknown = true;
            } else {
                stmt.ExecuteNoCursor(bind.sql);
                if (bind.count_rows) {
                    rows_affected = stmt.RecordsAffected();
                }
                if (is_ddl) {
                    // The ATTACH reloads its tables once this commits.
                    NoteFirebirdDdl(context, *bind.attach.catalog);
                }
            }
            executions = 1;
        } else {
            auto &conn = GetFirebirdWriteConnection(context, *bind.attach.catalog, bind.lock_timeout_s);
            cancel = make_uniq<FirebirdCancelGuard>(context, &conn);
            FirebirdStatement stmt(conn, bind.sql, FirebirdStatement::PrepareOnlyTag {});
            CheckStatementType(stmt, false);
            const int statement_type = stmt.StatementType();
            // Firebird 4+ batches when asked and possible; otherwise per row.
            std::unique_ptr<FirebirdParamEncoder> encoder;
            std::unique_ptr<FirebirdBatchWriter> batch;
            if (bind.batch_size > 0) {
                encoder = make_uniq<FirebirdParamEncoder>(stmt, bind.source_types, bind.attach.none_encoding, true);
                std::string why;
                batch = FirebirdBatchWriter::TryCreate(conn, stmt, *encoder, statement_type, bind.count_rows, &why);
                if (!batch) {
                    encoder.reset();
                    obs->SetWriteNote("batch: " + why);
                }
            }
            if (!encoder) {
                encoder = make_uniq<FirebirdParamEncoder>(stmt, bind.source_types, bind.attach.none_encoding);
            }
            write_mode = batch ? "batch" : "row";

            // The source is read as a stream, a chunk at a time: its connection
            // buffers a chunk or two ahead of the writes (DuckDB's default read-ahead is
            // about 1 MB on 1.5 and 10 MB on 2.0, often 100,000 rows). Writing to
            // Firebird is the slow side, so a longer read-ahead gains nothing; it
            // would only hold more memory, and a source that fails within it
            // would fail before the rows ahead of the failure are written.
            Connection con(*context.db);
#ifdef FIREBIRD_DUCKDB_V2
            auto read_ahead = con.Query("SET max_streaming_buffer_size = '1KB'");
#else
            auto read_ahead = con.Query("SET streaming_buffer_size = '1KB'");
#endif
            if (read_ahead->HasError()) {
                throw InternalException("%s: could not limit the source's read-ahead: %s", kFunctionName,
                                        read_ahead->GetError());
            }
#ifdef FIREBIRD_DUCKDB_V2
            auto submitted = con.Submit(bind.source);
            if (submitted->HasError()) {
                throw InvalidInputException("%s: the source query failed: %s", kFunctionName, submitted->GetError());
            }
            QueryResultStream<> source(std::move(submitted));
#else
            auto result = con.SendQuery(bind.source);
            if (result->HasError()) {
                throw InvalidInputException("%s: the source query failed: %s", kFunctionName, result->GetError());
            }
            auto &source = *result;
#endif
            int64_t committed = 0;
            int64_t added = 0;  // rows encoded (= executions in the per-row mode)
            auto kept = [&]() -> std::string {
                return committed > 0 ? " Source rows 1 to " + std::to_string(committed) +
                                           " were committed (commit_every); the later ones are rolled back."
                                     : " Nothing of this call is kept: the transaction is rolled back.";
            };
            auto fail = [&](int64_t row, const std::string &message) {
                throw InvalidInputException("%s: source row %lld failed: %s%s", kFunctionName,
                                            static_cast<long long>(row), message, kept());
            };
            // Sends the pending batch; its rows count as executions.
            auto flush = [&]() {
                if (!batch || batch->Pending() == 0) {
                    return;
                }
                const int64_t first = executions;
                auto res = batch->Execute();
                executions += static_cast<int64_t>(res.executed);
                if (res.affected < 0) {
                    rows_unknown = true;
                } else {
                    rows_affected += res.affected;
                }
                if (res.failed && res.whole_batch) {
                    throw InvalidInputException("%s: source rows %lld to %lld (one batch) failed: %s%s", kFunctionName,
                                                static_cast<long long>(first + 1),
                                                static_cast<long long>(first + static_cast<int64_t>(res.sent)),
                                                res.error, kept());
                }
                if (res.failed) {
                    fail(first + static_cast<int64_t>(res.failed_index) + 1, res.error);
                }
            };
            bool types_checked = false;
            while (true) {
                auto chunk = source.Fetch();
                // The source runs on its own connection, which the
                // interrupt doesn't reach: check between its chunks.
                if (context.IsInterrupted()) {
                    throw InterruptException();
                }
                if (!chunk || chunk->size() == 0) {
                    break;
                }
                if (!types_checked) {
                    // The encoder reads each value as the type found at bind.
                    // DuckDB doesn't bind a prepared statement again when a
                    // table the source reads changes (it isn't a dependency
                    // of this statement), so a column now of another type
                    // would be misread (5 read as 0.05).
                    const auto &now = chunk->GetTypes();
                    if (now.size() != bind.source_types.size()) {
                        throw InvalidInputException("%s: the source query returned %llu column(s) when the call was "
                                                    "bound and returns %llu now; prepare the statement again.%s",
                                                    kFunctionName,
                                                    static_cast<unsigned long long>(bind.source_types.size()),
                                                    static_cast<unsigned long long>(now.size()), kept());
                    }
                    for (idx_t c = 0; c < now.size(); ++c) {
                        if (now[c] != bind.source_types[c]) {
                            throw InvalidInputException(
                                "%s: source column %llu was %s when the call was bound and is %s now; "
                                "prepare the statement again.%s",
                                kFunctionName, static_cast<unsigned long long>(c + 1),
                                bind.source_types[c].ToString(), now[c].ToString(), kept());
                        }
                    }
                    types_checked = true;
                }
                for (idx_t r = 0; r < chunk->size(); ++r) {
                    try {
                        encoder->Encode(*chunk, r);
                        if (batch) {
                            batch->Add();
                        } else {
                            stmt.ExecuteWithInput(bind.sql);
                            if (bind.count_rows) {
                                rows_affected += stmt.RecordsAffected();
                            }
                        }
                    } catch (std::exception &ex) {
                        // The rows before it go first, so a failure among
                        // them is named, as one row at a time would; not on
                        // a connection the error showed is gone.
                        const std::string error = ErrorData(ex).RawMessage();
                        if (!conn.IsBroken()) {
                            flush();
                        }
                        fail(added + 1, error);
                    }
                    ++added;
                    if (!batch) {
                        ++executions;
                    } else if (static_cast<int64_t>(batch->Pending()) >= bind.batch_size || batch->Full()) {
                        flush();
                    }
                    if (bind.commit_every > 0 && added % bind.commit_every == 0) {
                        flush();
                        // A failed commit keeps only what earlier boundaries
                        // committed; once it succeeds, these rows are kept too,
                        // even if the next write transaction fails to start.
                        try {
                            conn.CommitWrite();
                        } catch (std::exception &ex) {
                            throw InvalidInputException("%s: the commit after source row %lld failed: %s%s",
                                                        kFunctionName, static_cast<long long>(added),
                                                        ErrorData(ex).RawMessage(), kept());
                        }
                        committed = executions;
                        try {
                            conn.StartWriteTransaction(bind.lock_timeout_s);
                        } catch (std::exception &ex) {
                            throw InvalidInputException("%s: the write transaction after source row %lld "
                                                        "could not start: %s%s",
                                                        kFunctionName, static_cast<long long>(added),
                                                        ErrorData(ex).RawMessage(), kept());
                        }
                    }
                }
            }
            flush();
            if (source.HasError()) {
                throw InvalidInputException("%s: the source query failed after %lld row(s): %s%s", kFunctionName,
                                            static_cast<long long>(added), source.GetError(), kept());
            }
        }
#ifdef FIREBIRD_DUCKDB_V2
        // DuckDB 2.0 runs this statement's result lazily and rolls the
        // statement back when its client closes before reading it all
        // (fetchone(), then close): the write would be lost without an
        // error. In autocommit this call is the whole statement (checked
        // above), so nothing after it can fail or write: commit the Firebird
        // write here, before the row is returned. Inside BEGIN ... COMMIT
        // nothing changes. (1.5 materializes the result instead; see the
        // bind.)
        if (context.transaction.IsAutoCommit() && !create_db) {
            // The guard goes before the commit, which may give the
            // connection back (a guard must not outlive it); no cancel is
            // sent after this. A raise sent before it could still land on
            // the commit, and an interrupt that came after the last call
            // would be raised by DuckDB once the write had committed. Either
            // way the statement was interrupted: it doesn't commit, and the
            // write rolls back with it. One window remains: an interrupt
            // that lands during CommitFirebirdWriteNow itself is seen only
            // after the commit, so the statement can end as interrupted
            // with its write committed.
            auto *guarded = cancel ? cancel->Connection() : nullptr;
            cancel.reset();
            const bool cancel_sent = guarded && guarded->CancelSent();
            if (cancel_sent || context.IsInterrupted()) {
                obs->SetWriteResult(write_mode, executions, -1);
                obs->SetErrorIfEmpty(cancel_sent ? FirebirdInterruptMessage(*guarded)
                                                 : std::string(InterruptException::INTERRUPT_MESSAGE));
                throw InterruptException();
            }
            CommitFirebirdWriteNow(context, *bind.attach.catalog);
        }
#endif
    } catch (std::exception &ex) {
        // A cancel the watcher sent ended a Firebird call: CheckStatus threw
        // it as InterruptException, or (a batch) it was noted on the
        // connection and wrapped in a write error. Either way it is the
        // interrupt; so is the source loop's own check.
        auto *cancelled_conn = cancel ? cancel->Connection() : nullptr;
        if (cancelled_conn && !cancelled_conn->CancelAnswered()) {
            cancelled_conn = nullptr;
        }
        if (cancelled_conn || ErrorData(ex).Type() == ExceptionType::INTERRUPT) {
            const std::string message = cancelled_conn ? FirebirdInterruptMessage(*cancelled_conn)
                                                       : std::string(InterruptException::INTERRUPT_MESSAGE);
            cancel.reset();
            // The write transaction rolls back with the DuckDB statement.
            obs->SetWriteResult(write_mode, executions, -1);
            obs->SetErrorIfEmpty(message);
            throw InterruptException();
        }
        cancel.reset();
        ErrorData error(ex);
        const bool redact = bind.logged_sql != bind.sql;
        if (redact) {
            error = ErrorData(error.Type(), RedactMessage(error.RawMessage(), bind));
        }
        obs->SetWriteResult(write_mode, executions, -1);
        obs->SetError(error.RawMessage());
        if (redact) {
            error.Throw();
        }
        throw;
    }
    obs->SetWriteResult(write_mode, executions, rows_unknown ? -1 : rows_affected);
    obs->AddFirebirdTimeUs(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    obs->UpdateTotalTimeUs();

    output.SetCardinality(1);
    output.data[0].SetValue(0, rows_unknown ? Value(LogicalType::BIGINT) : Value::BIGINT(rows_affected));
    output.data[1].SetValue(0, Value::BIGINT(executions));
}

// --- firebird_clear_cache(alias) ----------------------------------------------

struct FirebirdClearCacheBindData : public TableFunctionData {
    FirebirdAttachHandle attach;
};

struct FirebirdClearCacheState : public GlobalTableFunctionState {
    bool done = false;
};

unique_ptr<FunctionData> FirebirdClearCacheBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                                                vector<Identifier> &names) {
#else
                                                vector<string> &names) {
#endif
    if (input.inputs.size() != 1 || input.inputs[0].IsNull()) {
        throw BinderException("firebird_clear_cache(alias) requires a non-NULL alias");
    }
    auto bind = make_uniq<FirebirdClearCacheBindData>();
    bind->attach = GetFirebirdAttachHandle(context, input.inputs[0].ToString(), "firebird_clear_cache");
    return_types = {LogicalType::BOOLEAN};
#ifdef FIREBIRD_DUCKDB_V2
    names = {Identifier("cleared")};
#else
    names = {"cleared"};
#endif
    return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> FirebirdClearCacheInit(ClientContext &, TableFunctionInitInput &) {
    return make_uniq<FirebirdClearCacheState>();
}

void FirebirdClearCacheFunction(ClientContext &, TableFunctionInput &data, DataChunk &output) {
    auto &state = data.global_state->Cast<FirebirdClearCacheState>();
    if (state.done) {
        output.SetCardinality(0);
        return;
    }
    state.done = true;
    ClearFirebirdCatalogCache(*data.bind_data->Cast<FirebirdClearCacheBindData>().attach.catalog);
    output.SetCardinality(1);
    output.data[0].SetValue(0, Value::BOOLEAN(true));
}

} // namespace

TableFunction GetFirebirdClearCacheFunction() {
    return TableFunction("firebird_clear_cache",
#ifdef FIREBIRD_DUCKDB_V2
                         FunctionSignature().AddPositionalOnly("alias", LogicalType::VARCHAR),
#else
                         {LogicalType::VARCHAR},
#endif
                         FirebirdClearCacheFunction, FirebirdClearCacheBind, FirebirdClearCacheInit);
}

TableFunction GetFirebirdExecuteFunction() {
#ifdef FIREBIRD_DUCKDB_V2
    TableFunction fn(kFunctionName,
                     FunctionSignature()
                         .AddPositionalOnly("alias", LogicalType::VARCHAR)
                         .AddPositionalOnly("sql", LogicalType::VARCHAR)
                         .AddKeywordOnly("source", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("commit_every", LogicalType::BIGINT, Value(LogicalType::BIGINT))
                         .AddKeywordOnly("count_rows", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN))
                         .AddKeywordOnly("batch_size", LogicalType::BIGINT, Value(LogicalType::BIGINT)),
                     FirebirdExecuteFunction, FirebirdExecuteBind, FirebirdExecuteInitGlobal);
#else
    TableFunction fn(kFunctionName, {LogicalType::VARCHAR, LogicalType::VARCHAR}, FirebirdExecuteFunction,
                     FirebirdExecuteBind, FirebirdExecuteInitGlobal);
    fn.named_parameters["source"] = LogicalType::VARCHAR;
    fn.named_parameters["commit_every"] = LogicalType::BIGINT;
    fn.named_parameters["count_rows"] = LogicalType::BOOLEAN;
    fn.named_parameters["batch_size"] = LogicalType::BIGINT;
#endif
    fn.projection_pushdown = false;
    return fn;
}

#ifdef FIREBIRD_DUCKDB_V2
// Marks the firebird_execute call that is the whole statement: the
// optimized plan is the call itself, or projections that only choose its
// columns. Anything else (an expression, a filter, a join, UNION ALL, an
// INSERT ... SELECT) runs after the call or beside it, and could fail or
// write after the call's autocommit commit. Runs after DuckDB's optimizers;
// a plan the optimizer never sees (optimizer disabled) marks nothing, so its
// autocommit call is refused.
static void MarkWholeStatement(OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
    LogicalOperator *op = plan.get();
    // PREPARE ... AS <statement>, and an EXECUTE that binds the prepared
    // statement again: the statement's plan is the child.
    while (op &&
           (op->type == LogicalOperatorType::LOGICAL_PREPARE || op->type == LogicalOperatorType::LOGICAL_EXECUTE) &&
           op->children.size() == 1) {
        op = op->children[0].get();
    }
    while (op && op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
        for (auto &expr : op->expressions) {
            if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
                return;
            }
        }
        if (op->children.size() != 1) {
            return;
        }
        op = op->children[0].get();
    }
    if (!op || op->type != LogicalOperatorType::LOGICAL_GET) {
        return;
    }
    auto &get = op->Cast<LogicalGet>();
    if (get.function.GetName() == kFunctionName && get.bind_data) {
        get.bind_data->Cast<FirebirdExecuteBindData>().whole_statement = true;
    }
}

void RegisterFirebirdExecuteOptimizer(DBConfig &config) {
    OptimizerExtension extension;
    extension.optimize_function = MarkWholeStatement;
    OptimizerExtension::Register(config, std::move(extension));
}
#endif

} // namespace duckdb
