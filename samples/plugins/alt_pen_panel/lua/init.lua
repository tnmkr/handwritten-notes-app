-- Replaces the provider for the existing panel id. The user's placement,
-- size and visibility for "pen.panel" are kept; only the content changes.
host.ui.register_panel {
  id = "pen.panel",
  title = "Ink",
  icon = "pen",
  rml = "ui/pen_panel_alt.rml",
  rcss = { "ui/pen_panel_alt.rcss" },
  size = { min_width = 200, min_height = 88, preferred_width = 300 },
}

host.commands.register {
  id = "ink.cycle_tip",
  title = "Cycle tip",
  run = function()
    host.pen.set_tip((host.pen.get().tip + 1) % 3)
  end,
}
