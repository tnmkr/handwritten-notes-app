-- Core UI plugin: composition only.
--
-- The pen panel is content: it has no position, no slot and no screen-size
-- logic. The workbench wraps it in a container; the user decides where it lives.
host.ui.register_panel {
  id = "pen.panel",
  title = "Pen",
  icon = "pen",
  rml = "ui/pen_panel.rml",
  rcss = { "ui/pen_panel.rcss" },
  -- Presentation hints only (dp); used for measuring and clamping.
  size = { min_width = 200, min_height = 88, preferred_width = 320 },
}

-- The editor's main content is the host-rendered Ink canvas.
host.ui.register_screen { id = "editor", title = "Editor", main = "canvas" }

-- First-run preset: initial workspace layout only. The user's layout.json
-- overrides it; the user can float, dock or resize the panel at any time.
host.layout.register_preset {
  id = "core.editor",
  screen = "editor",
  panels = {
    { id = "pen.panel", dock = "bottom", size = "auto" },
  },
}

host.commands.register {
  id = "pen.reset",
  title = "Reset pen",
  icon = "undo",
  run = function() host.pen.reset() end,
}
