#include "rfl_parser.hpp"
#include "rfl_frontend.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "runtime/query_result.hpp"
#include "tinytest.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>

static std::string test_path(std::string const& relative) {
    return (std::filesystem::path(RFL_TEST_DATA_DIR) / relative).string();
}

suite("Engine Multi-File Loading") {
    it("reports the same source error for file, memory and editor inputs") {
        auto const source = std::string(R"(
            declare Item value: int end
            rule "Bad" when $item: Item(unknown == 1)
            then halt end
        )");
        auto path = std::filesystem::temp_directory_path() /
            ("rulesforge-frontend-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".rfl");
        struct TempSource {
            std::filesystem::path path;
            ~TempSource() {
                std::error_code error;
                std::filesystem::remove(path, error);
            }
        } cleanup{path};
        {
            std::ofstream file(path, std::ios::binary);
            file << source;
            check(static_cast<bool>(file));
        }
        auto const name = path.generic_string();
        ParsingResult disk;
        check(build_knowledge_base(disk, name) == nullptr);
        check(!disk.success);
        check_equal(disk.errors.size(), 1u);

        ParsingResult memory;
        check(build_knowledge_base(source, memory, name, false) == nullptr);
        check(!memory.success);
        check_equal(memory.errors.size(), 1u);
        auto editor = rulesforge::compile_rfl_frontend(source, name);
        check(!editor.ok);
        check_equal(editor.errors.size(), 1u);
        check_equal(memory.errors.front().to_string(), disk.errors.front().to_string());
        check_equal(editor.errors.front().to_string(), disk.errors.front().to_string());
        check_equal(editor.errors.front().file_name, name);
    }

    it("uses the same generated RFL validation for CSV and the editor") {
        std::string const csv =
            "DECLARE,Item,value: int\n"
            "DECLARE,Result,value: int\n"
            ",CONDITION: Item(value > $1),\"ACTION: insert Result { value = $missing.value }\"\n"
            "Invalid,3,value\n";
        ParsingResult runtime;
        check(build_knowledge_base_from_csv_string(csv, runtime, "parity.csv") == nullptr);
        check(!runtime.success);
        check_equal(runtime.errors.size(), 1u);
        auto editor = rulesforge::compile_decision_table_frontend(csv, "parity.csv");
        check(!editor.ok);
        check_equal(editor.errors.size(), 1u);
        check_equal(editor.errors.front().to_string(), runtime.errors.front().to_string());
        check_contains(editor.errors.front().message.c_str(), "$missing");
    }

    group("Multi-File Loading (API)") {
        it("loads multiple files") {
            std::vector<std::string> files = {
                test_path("test_file1.rfl"),
                test_path("test_file2.rfl")
            };

            ParsingResult result;
            auto kb = build_knowledge_base(files, {}, result);


            check(result.success);
            check(kb != nullptr);

            auto session = kb->create_session();
            check(session != nullptr);

            auto factA = std::make_shared<Fact>();
            factA->type = "test.multi.FactA";
            factA->fields["value"] = "Hello from A";
            session->add_fact(factA);

            auto factB = std::make_shared<Fact>();
            factB->type = "test.multi.FactB";
            factB->fields["value"] = (int64_t)42;
            session->add_fact(factB);

            int fired = session->fire_all_rules();
            check(fired == 3);

            auto filter = std::make_shared<Fact>();
            filter->type = "test.multi.FactA";
            filter->fields["value"] = "Hello from A";
            auto matched = session->execute_query("GetFactA", {filter.get()});
            check(matched.success());
            check(matched.size() == 1u);
            if (matched.size() == 1u) {
                auto fact = matched.single().get("$a");
                check(fact.has_value());
                if (fact) check((*fact)->id == factA->id);
            }

            auto unmatched_filter = std::make_shared<Fact>();
            unmatched_filter->type = "test.multi.FactA";
            unmatched_filter->fields["value"] = "Does not match";
            auto unmatched = session->execute_query("GetFactA", {unmatched_filter.get()});
            check(unmatched.success());
            check(unmatched.empty());
        }
    }

    group("Import Statement") {
        it("resolves imports correctly") {
            std::string rules_file = test_path("multi/rules.rfl");
            std::string base = std::filesystem::path(RFL_TEST_DATA_DIR).parent_path().string();
            std::vector<std::string> base_dirs = {base};

            ParsingResult result;
            auto kb = build_knowledge_base(rules_file, base_dirs, result);

            check(result.success);
            check(kb != nullptr);

            auto session = kb->create_session();
            check(session != nullptr);

            auto factA = std::make_shared<Fact>();
            factA->type = "test.multi.FactA";
            factA->fields["value"] = "Hello from A";
            session->add_fact(factA);

            auto factB = std::make_shared<Fact>();
            factB->type = "test.multi.FactB";
            factB->fields["value"] = (int64_t)42;
            session->add_fact(factB);

            int fired = session->fire_all_rules();
            check(fired == 3);
        }
    }

    group("Wildcard Import") {
        it("imports all files from package") {
            std::string drl_content = R"(
package test.wildcard

import test.multi.*

rule "Use Imported Types"
when
    $a : FactA()
    $b : FactB()
then
    // Both facts present
end
)";

            std::filesystem::path base = std::filesystem::path(RFL_TEST_DATA_DIR).parent_path();
            std::filesystem::path temp_dir = base / "test" / "wildcard";
            std::filesystem::create_directories(temp_dir);
            std::filesystem::path temp_file = temp_dir / "main.rfl";
            {
                std::ofstream ofs(temp_file);
                ofs << drl_content;
            }

            std::vector<std::string> base_dirs = {base.string()};

            ParsingResult result;
            auto kb = build_knowledge_base(temp_file.string(), base_dirs, result);

            check(result.success);
            check(kb != nullptr);

            auto session = kb->create_session();

            auto factA = std::make_shared<Fact>();
            factA->type = "test.multi.FactA";
            factA->fields["value"] = "Test";
            session->add_fact(factA);

            auto factB = std::make_shared<Fact>();
            factB->type = "test.multi.FactB";
            factB->fields["value"] = (int64_t)1;
            session->add_fact(factB);

            int fired = session->fire_all_rules();
            check(fired >= 1);

            std::filesystem::remove(temp_file);
            std::filesystem::remove(temp_dir);
        }
    }
}
