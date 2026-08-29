#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// Full-screen book list: every book on the SD card, most recently opened first,
// rendered with the standard GUI.drawList() title/author/file-icon row.
//
// Memory shape (ESP32-C3, no PSRAM): the scan keeps only a path + a recency rank
// per book, capped at MAX_BOOKS. Titles and authors are resolved from the on-SD
// metadata cache for the *visible page only* and cached in pageRows, so neither RAM
// nor SD I/O scales with library size, and moving the selection within a page costs
// no SD access at all.
class LibraryActivity final : public Activity {
  // One book found on the SD card.
  struct LibraryEntry {
    std::string path;
    // Position in RecentBooksStore (0 = most recently opened), -1 when never opened.
    int16_t recentRank;
  };

  // Metadata resolved for one currently visible row.
  struct RowInfo {
    std::string title;
    std::string author;
  };

  ButtonNavigator buttonNavigator;

  std::vector<LibraryEntry> books;
  std::vector<RowInfo> pageRows;
  // Index into `books` that pageRows[0] describes; -1 when pageRows is stale.
  int pageRowsFirstIndex = -1;

  int selectorIndex = 0;
  bool scanned = false;
  // Confirm is typically still held when this activity opens from a menu; ignore
  // that first release so we don't immediately open whatever sits at index 0.
  bool lockNextConfirmRelease = false;

  // Scratch buffer for FsFile::getName(), allocated once in onEnter().
  std::unique_ptr<char[]> nameBuffer;

  void scanBooks();
  void sortBooks();
  // Resolves title/author for the rows starting at firstIndex, if not already cached.
  void ensurePageMetadata(int firstIndex, int rowCount);
  // Cached metadata for an absolute book index, or nullptr when it is off the cached page.
  const RowInfo* rowInfoAt(int index) const;
  int rowsPerPage() const;
  void openSelectedBook();

 public:
  explicit LibraryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Library", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
