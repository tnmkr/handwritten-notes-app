#include "ui/layout_store.h"

#include <nlohmann/json.hpp>

#include "test_harness.h"

TEST(LayoutStoreRoundTrip) {
  WorkspaceLayout layout;
  layout.screen = "editor";
  PanelIntent pen;
  pen.mode = PanelIntent::Mode::kFloating;
  pen.dock_edge = DockEdge::kRight;
  pen.dock_size_dp = 288;
  pen.anchor = Anchor::kTopLeft;
  pen.dx_dp = 24;
  pen.dy_dp = 36;
  pen.width_dp = 340;
  pen.height_dp = 210;
  layout.panels["pen.panel"] = pen;
  PanelIntent hidden;
  hidden.mode = PanelIntent::Mode::kHidden;
  layout.panels["notes.list"] = hidden;
  layout.provider["pen.panel"] = "sample.alt_pen_panel";

  const std::string text = SerializeLayout(layout);
  WorkspaceLayout parsed;
  std::string error;
  CHECK(ParseLayout(text, parsed, &error));
  CHECK(error.empty());
  CHECK(parsed.screen == "editor");
  CHECK(parsed.panels.size() == 2);
  const PanelIntent& got = parsed.panels.at("pen.panel");
  CHECK(got.mode == PanelIntent::Mode::kFloating);
  CHECK(got.dock_edge == DockEdge::kRight);
  CHECK(got.dock_size_dp == 288);
  CHECK(got.anchor == Anchor::kTopLeft);
  CHECK(got.dx_dp == 24);
  CHECK(got.dy_dp == 36);
  CHECK(got.width_dp == 340);
  CHECK(got.height_dp == 210);
  CHECK(parsed.panels.at("notes.list").mode == PanelIntent::Mode::kHidden);
  CHECK(parsed.provider.at("pen.panel") == "sample.alt_pen_panel");
}

TEST(LayoutStoreRejectsBadJsonAndVersion) {
  WorkspaceLayout out;
  std::string error;
  CHECK(!ParseLayout("{not json", out, &error));
  CHECK(!error.empty());
  CHECK(!ParseLayout("[]", out, &error));
  CHECK(!ParseLayout("{\"version\": 2, \"panels\": {}}", out, &error));
  CHECK(!ParseLayout("{\"panels\": {}}", out, &error));
  // A rejected parse must not clobber the output.
  WorkspaceLayout existing;
  existing.screen = "keep";
  CHECK(!ParseLayout("nope", existing, &error));
  CHECK(existing.screen == "keep");
}

TEST(LayoutStoreClampsDropsUnknownAndIgnoresUnknownKeys) {
  const std::string text = R"({
    "version": 1,
    "screen": "editor",
    "future_field": {"ignored": true},
    "panels": {
      "pen.panel": {
        "mode": "floating",
        "dock_edge": "right",
        "dock_size_dp": -50,
        "anchor": "top-left",
        "dx_dp": 999999,
        "dy_dp": -3,
        "width_dp": 0,
        "height_dp": 999999,
        "bogus": "ignored"
      },
      "bad id!": {"mode": "docked"},
      "bad mode": {"mode": "sideways"},
      "missing mode": {"dock_edge": "left"}
    },
    "provider": {
      "pen.panel": "sample.alt_pen_panel",
      "unknown": 42
    }
  })";
  WorkspaceLayout parsed;
  std::string error;
  CHECK(ParseLayout(text, parsed, &error));
  CHECK(parsed.panels.size() == 1);
  const PanelIntent& pen = parsed.panels.at("pen.panel");
  CHECK(pen.mode == PanelIntent::Mode::kFloating);
  CHECK(pen.dock_edge == DockEdge::kRight);
  CHECK(pen.dock_size_dp == 0);
  CHECK(pen.anchor == Anchor::kTopLeft);
  CHECK(pen.dx_dp == 8192);
  CHECK(pen.dy_dp == 0);
  CHECK(pen.width_dp == 1);
  CHECK(pen.height_dp == 8192);
  CHECK(parsed.provider.size() == 1);
  CHECK(parsed.provider.at("pen.panel") == "sample.alt_pen_panel");
}

TEST(LayoutStoreFileSaveLoadRoundTrip) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "notes_layout_store_test";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::filesystem::path file = dir / "layout.json";

  WorkspaceLayout layout;
  PanelIntent pen;
  pen.mode = PanelIntent::Mode::kDocked;
  pen.dock_edge = DockEdge::kBottom;
  pen.dock_size_dp = 176;
  layout.panels["pen.panel"] = pen;

  std::string error;
  CHECK(SaveLayoutFile(file, layout, &error));
  WorkspaceLayout loaded;
  CHECK(LoadLayoutFile(file, loaded, &error));
  CHECK(loaded.panels.at("pen.panel").dock_size_dp == 176);
  CHECK(loaded.panels.at("pen.panel").dock_edge == DockEdge::kBottom);

  // Saving again replaces the existing file.
  layout.panels["pen.panel"].mode = PanelIntent::Mode::kHidden;
  CHECK(SaveLayoutFile(file, layout, &error));
  WorkspaceLayout loaded2;
  CHECK(LoadLayoutFile(file, loaded2, &error));
  CHECK(loaded2.panels.at("pen.panel").mode == PanelIntent::Mode::kHidden);

  std::filesystem::remove_all(dir, ec);
}
