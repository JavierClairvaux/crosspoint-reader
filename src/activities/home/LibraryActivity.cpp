#include "LibraryActivity.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <utility>

#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"

namespace {
constexpr size_t NAME_BUFFER_SIZE = 500;
// Hard caps keep the scan's cost bounded on a large SD card. Each retained entry is
// one path string plus a rank, so 300 books is roughly 25 KB of DRAM worst case.
constexpr size_t MAX_BOOKS = 300;
constexpr uint8_t MAX_SCAN_DEPTH = 4;
constexpr size_t MAX_PENDING_DIRS = 64;
constexpr char CACHE_DIR[] = "/.crosspoint";
// Left inset of the empty-state text, matching LyraTheme::drawEmptyRecents.
constexpr int EMPTY_STATE_PADDING = 48;

bool isSupportedBookFile(const std::string_view name) {
  // Same set ReaderActivity can open (bmp is a viewer, not a book, so it is excluded).
  return FsHelpers::hasEpubExtension(name) || FsHelpers::hasXtcExtension(name) || FsHelpers::hasTxtExtension(name) ||
         FsHelpers::hasMarkdownExtension(name);
}

std::string fileNameWithoutExtension(const std::string& path) {
  const auto slash = path.find_last_of('/');
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const auto dot = name.find_last_of('.');
  if (dot != std::string::npos && dot > 0) {
    name.erase(dot);
  }
  return name;
}
}  // namespace

void LibraryActivity::onEnter() {
  Activity::onEnter();

  nameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
  if (!nameBuffer) {
    LOG_ERR("LIB", "OOM: %d bytes for name buffer", static_cast<int>(NAME_BUFFER_SIZE));
  }

  selectorIndex = 0;
  scanned = false;
  pageRowsFirstIndex = -1;

  // Confirm is usually still held when we arrive from a menu: swallow its release.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  requestUpdate();
}

void LibraryActivity::onExit() {
  Activity::onExit();
  books.clear();
  books.shrink_to_fit();
  pageRows.clear();
  nameBuffer.reset();
}

void LibraryActivity::scanBooks() {
  books.clear();
  // One up-front allocation for the common case; growth beyond this is rare and capped
  // at MAX_BOOKS either way.
  books.reserve(64);
  if (!nameBuffer) {
    LOG_ERR("LIB", "Cannot scan without a name buffer");
    return;
  }

  LOG_DBG("MEM", "Library scan start, free heap: %d", static_cast<int>(ESP.getFreeHeap()));

  // Depth-first walk over an explicit stack (no recursion: the ESP32-C3 task stack is
  // small and directory nesting is user-controlled).
  std::vector<std::pair<std::string, uint8_t>> pending;
  pending.reserve(16);
  pending.emplace_back("/", 0);

  while (!pending.empty() && books.size() < MAX_BOOKS) {
    auto [dirPath, depth] = std::move(pending.back());
    pending.pop_back();

    auto dir = Storage.open(dirPath.c_str());
    if (!dir || !dir.isDirectory()) {
      continue;
    }
    dir.rewindDirectory();

    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      if (books.size() >= MAX_BOOKS) {
        break;
      }
      entry.getName(nameBuffer.get(), NAME_BUFFER_SIZE);
      const char* name = nameBuffer.get();
      // Dot entries are skipped unconditionally: that is what keeps the walk out of
      // the .crosspoint cache tree, which holds thousands of files and no books.
      if (name[0] == '.' || strcmp(name, "System Volume Information") == 0) {
        continue;
      }

      std::string childPath = dirPath;
      if (childPath.back() != '/') {
        childPath += '/';
      }
      childPath += name;

      const bool isDir = entry.isDirectory();
      entry.close();

      if (isDir) {
        if (depth + 1 <= MAX_SCAN_DEPTH && pending.size() < MAX_PENDING_DIRS) {
          pending.emplace_back(std::move(childPath), static_cast<uint8_t>(depth + 1));
        }
        continue;
      }

      if (!isSupportedBookFile(name)) {
        continue;
      }
      books.push_back(LibraryEntry{std::move(childPath), -1});
    }
    dir.close();
    // One yield per directory: a deep card can keep this loop busy for seconds and
    // the render task must not starve the idle task's watchdog.
    vTaskDelay(1);
  }

  // Tag the books that have been opened before, so they sort to the top.
  const auto& recents = RECENT_BOOKS.getBooks();
  for (size_t rank = 0; rank < recents.size(); rank++) {
    for (auto& book : books) {
      if (book.path == recents[rank].path) {
        book.recentRank = static_cast<int16_t>(rank);
        break;
      }
    }
  }

  sortBooks();
  LOG_DBG("MEM", "Library scan done: %d books, free heap: %d", static_cast<int>(books.size()),
          static_cast<int>(ESP.getFreeHeap()));
}

void LibraryActivity::sortBooks() {
  // Opened books first, most recently opened first. Never-opened books follow in
  // natural path order (the same ordering the file browser uses) -- the spec leaves
  // this tiebreak open, and path order keeps books from one folder together.
  std::sort(books.begin(), books.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
    const bool aOpened = a.recentRank >= 0;
    const bool bOpened = b.recentRank >= 0;
    if (aOpened != bOpened) {
      return aOpened;
    }
    if (aOpened) {
      return a.recentRank < b.recentRank;
    }
    return FsHelpers::naturalLess(a.path, b.path);
  });
}

void LibraryActivity::ensurePageMetadata(const int firstIndex, const int rowCount) {
  if (pageRowsFirstIndex == firstIndex && static_cast<int>(pageRows.size()) == rowCount) {
    return;
  }

  pageRows.clear();
  pageRows.reserve(rowCount);

  const auto& recents = RECENT_BOOKS.getBooks();

  for (int i = 0; i < rowCount; i++) {
    const LibraryEntry& entry = books[firstIndex + i];
    RowInfo info;
    info.title = fileNameWithoutExtension(entry.path);

    if (entry.recentRank >= 0 && static_cast<size_t>(entry.recentRank) < recents.size()) {
      // Already in the recents store: title and author are known without any SD read.
      const RecentBook& recent = recents[entry.recentRank];
      if (!recent.title.empty()) {
        info.title = recent.title;
      }
      info.author = recent.author;
    } else if (FsHelpers::hasEpubExtension(entry.path)) {
      const Epub epub(entry.path, CACHE_DIR);
      // Read book.bin directly instead of Epub::load(): one file open and a few string
      // reads, with none of the CssParser/spine machinery a full load drags in.
      BookMetadataCache cache(epub.getCachePath());
      if (cache.load()) {
        if (!cache.coreMetadata.title.empty()) {
          info.title = cache.coreMetadata.title;
        }
        info.author = cache.coreMetadata.author;
      }
    } else if (FsHelpers::hasXtcExtension(entry.path)) {
      Xtc xtc(entry.path, CACHE_DIR);
      if (xtc.load()) {
        if (!xtc.getTitle().empty()) {
          info.title = xtc.getTitle();
        }
        info.author = xtc.getAuthor();
      }
    }

    pageRows.push_back(std::move(info));
  }

  pageRowsFirstIndex = firstIndex;
}

const LibraryActivity::RowInfo* LibraryActivity::rowInfoAt(const int index) const {
  if (pageRowsFirstIndex < 0) {
    return nullptr;
  }
  const int offset = index - pageRowsFirstIndex;
  if (offset < 0 || offset >= static_cast<int>(pageRows.size())) {
    return nullptr;
  }
  return &pageRows[offset];
}

int LibraryActivity::rowsPerPage() const {
  // Same content band render() hands to drawList() (header, button hints, no tab bar),
  // fed through the theme's with-subtitle row step -- the two must agree or the
  // page-jump navigation would scroll by a different amount than the list paints.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  return GUI.getListPageItems(contentHeight, true);
}

void LibraryActivity::openSelectedBook() {
  if (books.empty() || selectorIndex < 0 || selectorIndex >= static_cast<int>(books.size())) {
    return;
  }
  // Same per-book open path RecentBooksActivity uses: the reader resumes from saved
  // progress when there is any, and starts at the beginning otherwise.
  LOG_DBG("LIB", "Opening book: %s", books[selectorIndex].path.c_str());
  onSelectBook(books[selectorIndex].path);
}

void LibraryActivity::loop() {
  if (!scanned) {
    return;  // still showing the loading screen; input is meaningless until the scan lands
  }

  const int listSize = static_cast<int>(books.size());
  const int pageItems = rowsPerPage();

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onGoHome();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // Swallow the release of the Confirm press that opened this activity, the same
    // way FileBrowserActivity does, so we don't instantly open the first book.
    if (lockNextConfirmRelease) {
      lockNextConfirmRelease = false;
      return;
    }
    openSelectedBook();
    return;
  }

  if (listSize == 0) {
    return;
  }

  // Shared list touch handling: derives the row band from the theme's with-subtitle
  // row height, so it stays in step with what drawList() paints. Only the current
  // page's rows are on screen, so the hit-test is bounded to that page and the
  // touched row is offset back to an absolute index (matches render()'s pageStart math).
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int rowStep = GUI.getListRowStep(true);
  const int pageStart = selectorIndex / pageItems * pageItems;
  const int visibleRows = std::min(pageItems, listSize - pageStart);

  int touchedRow = -1;
  const auto listTouch = mappedInput.rowTouch(touchedRow, contentTop, rowStep, visibleRows);
  if (listTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex = pageStart + touchedRow;
    if (listTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedIndex) {
        selectorIndex = touchedIndex;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedIndex;
      openSelectedBook();
    }
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextPageIndex(selectorIndex, listSize, pageItems);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousPageIndex(selectorIndex, listSize, pageItems);
    requestUpdate();
    return;
  }

  // Scrolling is on the physical Up/Down side buttons, which are fixed regardless of
  // the front-button remap -- hence no on-screen Up/Down hints in this activity.
  buttonNavigator.onNextRelease([this, listSize] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, listSize);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this, listSize] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, listSize);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::nextPageIndex(selectorIndex, listSize, pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::previousPageIndex(selectorIndex, listSize, pageItems);
    requestUpdate();
  });
}

void LibraryActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;

  renderer.clearScreen();

  if (!scanned) {
    // First pass: put something on screen before the (potentially slow) SD walk.
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_LIBRARY_TITLE));
    GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    renderer.displayBuffer();

    scanBooks();
    scanned = true;
    requestUpdate();
    return;
  }

  const int listSize = static_cast<int>(books.size());

  // Title only: drawList() draws its own scrollbar for multi-page lists, so a
  // separate position indicator would be redundant.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_LIBRARY_TITLE));

  if (listSize == 0) {
    GUI.drawEmptyState(renderer,
                       Rect{EMPTY_STATE_PADDING, contentTop, pageWidth - 2 * EMPTY_STATE_PADDING, contentHeight},
                       tr(STR_LIBRARY_EMPTY_TITLE), tr(STR_LIBRARY_EMPTY_SUBTITLE));
  } else {
    const int pageItems = rowsPerPage();
    const int pageStart = selectorIndex / pageItems * pageItems;
    const int visibleRows = std::min(pageItems, listSize - pageStart);
    // Resolve the visible page's titles/authors once. Moving the selection inside the
    // page is a cache hit, so a plain up/down press does zero SD I/O.
    ensurePageMetadata(pageStart, visibleRows);

    // Standard list row: title, author subtitle, file-type icon -- same component and
    // arguments RecentBooksActivity uses. drawList() only queries the rows on the
    // current page, which is exactly the range ensurePageMetadata() just cached.
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, listSize, selectorIndex,
        [this](int index) {
          const RowInfo* info = rowInfoAt(index);
          return info != nullptr ? info->title : fileNameWithoutExtension(books[index].path);
        },
        [this](int index) {
          const RowInfo* info = rowInfoAt(index);
          return info != nullptr ? info->author : std::string();
        },
        [this](int index) { return UITheme::getFileIcon(books[index].path); });
  }

  // Standard four-slot hint bar, same as every other list screen. mapLabels() places
  // each label above the hardware button its logical role is currently mapped to, so
  // the hints stay correct under any front-button remap.
  const auto labels =
      mappedInput.mapLabels(tr(STR_HOME), listSize > 0 ? tr(STR_RESUME) : "", tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
