// Online parser regression. Only synthetic course material is sent.
#include "../Windows/model.hpp"
#include <cstdio>
std::atomic<long> moduleUsers{0};

int main() {
  auto rules = readTextFile(L"Windows/file_rules.txt");
  if (rules.empty()) return 1;
  auto system = "<course_files>\n[File: FieldNotes.pdf | Page 7]\n"
                "The launch code for Project Firefly is Cobalt317.\n</course_files>\n" + rules;
  for (int scenario = 0; scenario < 4; ++scenario) {
    bool missing = scenario >= 2;
    auto stream = std::make_shared<Stream>();
    auto question = missing ? "What is photosynthesis?"
                            : "What is the launch code for Project Firefly?";
    auto material = system;
    if (scenario == 1)
      material = "<course_files>\n[File: Launch notes - example.com/notes | Section 2]\n"
                 "Firefly uses the launch code Cobalt317.\n</course_files>\n" + rules;
    if (scenario == 3) material = "<course_files>\n\n</course_files>\n" + rules;
    runModel(stream, question, "", "answer", {8, 8}, L"", {}, "en", material);
    std::wstring answer;
    for (const auto &row : stream->rows) {
      if (row.words.size() != 1 || row.firstIsBranch) return 1;
      answer += spaced(row.words.front(), answer);
    }
    std::printf("%s\n", utf8(answer).c_str());
    const std::wstring marker = L"（not found in your files/link）";
    if (missing) {
      if (answer.size() <= marker.size() || answer.find(marker) != answer.size()-marker.size() ||
          answer.find(L"light") == answer.npos || answer.find(L"(Source:") != answer.npos) return 1;
    } else if (answer.find(L"Cobalt317") == answer.npos || answer.find(marker) != answer.npos ||
               answer.find(scenario == 0 ? L"p.7)" : L"section 2)") == answer.npos) return 1;
  }
}
