#include "csv.h"
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<std::string> parseRecord(const std::string& row) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i < row.size(); ++i) {
        const char c = row[i];
        if (quoted && c == '"' && i + 1 < row.size() && row[i + 1] == '"') {
            field.push_back('"');
            ++i;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            fields.push_back(std::move(field));
            field.clear();
        } else {
            field.push_back(c);
        }
    }
    require(!quoted, "CSV record must close quoted fields");
    fields.push_back(std::move(field));
    return fields;
}
}

int main() {
    try {
        const std::string path = u8"C:\\Users\\José Silva\\arquivo, \"relatório\".txt";
        const std::string multiline = "linha 1\r\nlinha 2";
        const auto row = disk::csv::quote(path) + ',' + disk::csv::quote("diz \"olá\"") + ',' + disk::csv::quote(multiline);
        const auto fields = parseRecord(row);
        require(fields.size() == 3, "CSV parser must return three columns");
        require(fields[0] == path, "backslashes, comma, spaces and Unicode must round-trip unchanged");
        require(fields[1] == "diz \"olá\"", "embedded double quotes must follow CSV escaping");
        require(fields[2] == multiline, "line breaks inside a field must remain quoted");
        std::cout << "csv-tests: aprovado\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "csv-tests: falhou: " << error.what() << '\n';
        return 1;
    }
}
