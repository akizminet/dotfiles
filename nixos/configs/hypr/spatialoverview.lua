-- Phantomat: a zoomable, infinite-canvas window manager for Hyprland.
--
--   SUPER + CTRL + G   the zoomed-out canvas; type to search, Enter to go
--   CTRL + ,           (in the canvas) tune the look live; F1 lists every key
--
-- Edit and run `hyprctl reload`, or tune live: the tuner saves to
-- ~/.config/hypr/spatialoverview-tuning.lua, which is applied last.

local loaded = false
for _, plugin in ipairs(hl.get_loaded_plugins()) do
  if plugin.name == "spatialoverview" then
    loaded = true
    break
  end
end
if not loaded then
  return
end

hl.config({
  plugin = {
    spatialoverview = {
      layout = "grid",
      scale = 0.36,
      workspace_gap = 0,
      grid = {
        columns = 3,
        stagger = 0.0,
      },

      input = {
        pan_sensitivity = 1.0,
        drag_threshold = 10,
        touchpad_scroll_factor = 1.0,
        scroll_event_delay = 160,
      },

      animation = {
        enabled = true,
        speed = 8.0,
        bezier = "spatialOverviewEase",
      },

      distortion = {
        enabled = true,
        strength = 0.14,
        edge_scale = 1.08,
        feather = 0.025,
        transition_power = 1.0,
        edge_blur = 0.0,
        edge_blur_start = 0.45,
        vignette = 0.0,
        chromatic = 0.0,
      },

      workspace_outline = {
        enabled = false,
        width = 2,
        drop_width = 4,
        rounding = 14,
        opacity = 0.34,
        active_opacity = 0.82,
        drop_opacity = 1.0,
        drop_fill_opacity = 0.12,
      },

      canvas = {
        enabled = true,
        desktop_mode = true,
        persistent = true,
        initial_zoom = 0.72,
        min_zoom = 0.06,
        max_zoom = 2.5,
        zoom_step = 0.12,
        auto_float = true,
        auto_place = true,
        placement_gap = 40,
        space_pan = false,
        direct_input = true,
        hover_focus = true,
        minimap_enabled = true,
        minimap_width = 240,
        minimap_height = 150,
        minimap_margin = 24,
        minimap_opacity = 0.72,
        arrange_context_grouping = true,
        arrange_size_similarity = 0.12,
        arrange_resize_limit = 0.15,
        grid_enabled = true,
        grid_size = 80,
        grid_width = 1,
        grid_opacity = 0.16,
        grid_style = 1, -- 0 lines, 1 dots
        grid_dot_size = 3.2,
        background_dim = 0.35,
        viewport_enabled = false,
        viewport_width = 3,
        viewport_rounding = 18,
        viewport_border_opacity = 0.90,
        viewport_outside_opacity = 0.26,
        float_on_drag = true,
        allow_window_overflow = true,
        snap_viewport_on_pan = true,
        commit_viewport_on_close = true,
        snap_enabled = true,
        remember_layout = true,
      },

      navigator = {
        enabled = true,
        labels = true,
        dim_unmatched = 0.7,
        pointer = true,
        accent = "auto",
        mono_font = "MonaspiceAr Nerd Font Mono",

        hud_scale = 1.0,
        width = 720,
        top = 0.075,
        rows = 6,
        row_height = 58,
        rounding = 11,
        panel_opacity = 0.94,
        uppercase = true,
        letter_spacing = 1.0,
        query_size = 17,
        title_size = 14,
        detail_size = 10.5,
        corner_size = 12,
        label_size = 10.5,
        corner_labels = true,
        search_height = 60,
        search_border = 1.5,
        search_border_opacity = 0.85,
        search_border_color = "accent",
        search_glow = 0.3,
      },

      parallax = {
        enabled = true,
        strength = 0.06,
        depth = 0.12,
        desktop = false,
      },

      chrome_animation = {
        enabled = true,
        top_namespace = "ironbar",
        bottom_namespace = "",
        top_travel = 1.35,
        bottom_travel = 1.08,
        top_scale = 0.82,
        bottom_scale = 0.92,
        opacity = 0.0,
      },

      wallpaper = 0,
      blur = false,
      blur_strength = 0.7,
      shadow = {
        enabled = false,
        range = 36,
      },
    },
  },
})

hl.curve("spatialOverviewEase", {
  type = "bezier",
  points = { { 0.22, 1.0 }, { 0.36, 1.0 } },
})

-- Apply live-tuned overrides saved by Ctrl+, in ~/.config/hypr/spatialoverview-tuning.lua
if hl.plugin.spatialoverview.tuning_file then
  local ok, tuned = pcall(dofile, hl.plugin.spatialoverview.tuning_file())
  if ok and type(tuned) == "table" then
    local tree = {}
    for key, value in pairs(tuned) do
      local node, parts = tree, {}
      for part in string.gmatch(key, "[^:]+") do
        parts[#parts + 1] = part
      end
      for i = 1, #parts - 1 do
        node[parts[i]] = node[parts[i]] or {}
        node = node[parts[i]]
      end
      node[parts[#parts]] = value
    end
    hl.config({ plugin = { spatialoverview = tree } })
  end
end

-- Toggle zoomed-out canvas and search
hl.bind("SUPER + CTRL + G", function()
  hl.plugin.spatialoverview.overview("toggle all")
end)

local function canvas_or(action, fallback)
  return function()
    if not pcall(hl.plugin.spatialoverview.canvas, action) then
      for _, dispatcher in ipairs(fallback) do
        hl.dispatch(dispatcher)
      end
    end
  end
end

-- Recent windows (MRU switcher)
hl.unbind("ALT + TAB")
hl.unbind("ALT + SHIFT + TAB")
hl.bind("ALT + TAB", canvas_or("switch next", {
  hl.dsp.window.cycle_next(),
  hl.dsp.window.bring_to_top(),
}), { repeating = true })
hl.bind("ALT + SHIFT + TAB", canvas_or("switch prev", {
  hl.dsp.window.cycle_next({ next = false }),
  hl.dsp.window.bring_to_top(),
}), { repeating = true })

-- Nudge focused window on canvas / move window off canvas
for _, move in ipairs({
  { key = "left",  direction = "left" },
  { key = "right", direction = "right" },
  { key = "up",    direction = "up" },
  { key = "down",  direction = "down" },
}) do
  hl.unbind("SUPER + SHIFT + " .. move.key)
  hl.bind("SUPER + SHIFT + " .. move.key, canvas_or("nudge " .. move.direction, {
    hl.dsp.window.move({ direction = move.direction, group_aware = true }),
  }), { repeating = true })
end

-- Fill screen on canvas / toggle floating off canvas
hl.bind("SUPER + T", canvas_or("fill", {
  hl.dsp.window.float({ action = "toggle" }),
}))
hl.bind("SUPER + ALT + F", canvas_or("fill", {
  hl.dsp.window.fullscreen({ mode = 1 }),
}))

-- Pin window to screen on canvas
hl.bind("SUPER + O", canvas_or("pin", {
  hl.dsp.window.pin(),
}))

-- Disable grouping while on canvas (windows stack freely on canvas)
hl.unbind("SUPER + G")
hl.bind("SUPER + G", canvas_or("noop", {
  hl.dsp.group.toggle(),
}))

-- Workspaces / canvas places (1-9)
for i = 1, 9 do
  local ws = tostring(i)
  hl.unbind("SUPER + " .. i)
  hl.bind("SUPER + " .. i, canvas_or("go " .. i, {
    hl.dsp.focus({ workspace = i }),
  }))
  hl.unbind("SUPER + SHIFT + " .. i)
  hl.bind("SUPER + SHIFT + " .. i, canvas_or("send " .. i, {
    hl.dsp.window.move({ workspace = i }),
  }))
end

-- Focus nearest window on canvas (camera follows) / normal focus off canvas
for _, move in ipairs({
  { key = "left",  direction = "left" },
  { key = "right", direction = "right" },
  { key = "up",    direction = "up" },
  { key = "down",  direction = "down" },
}) do
  hl.unbind("SUPER + " .. move.key)
  hl.bind("SUPER + " .. move.key, function()
    if not pcall(hl.plugin.spatialoverview.navigate, move.direction) then
      hl.dispatch(hl.dsp.focus({ direction = move.direction }))
    end
  end)
end
