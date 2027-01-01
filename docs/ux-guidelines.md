# UX guidelines

The Arctic Controller has two interfaces that show the same heat pump:

- **Touch screen**: the M5Stack Tab5, 720x1280 portrait, LVGL. Used
  standing in a mechanical room, often at a glance.
- **Web dashboard**: `main/web/index.html`, served by the controller. Used
  from a laptop or a phone.

These are the rules for both. When a rule applies to one interface only,
it says so. `arctic-ux` owns this file; when a review settles a question
that will come up again, the answer is added here.

## Principles

1. **Same facts, same words, same colours.** A value, state, fault or
   event looks and reads the same on both interfaces: same label, same
   units and precision, same severity colour. If they disagree, one of
   them is a bug.
2. **Adapt the layout, not the meaning.** The touch screen is portrait,
   touch-only and glanceable; the web UI is wide or narrow, mouse or
   touch. Layout, density and navigation may differ; content and
   behaviour should not.
3. **Never show a made-up value.** Show `--` for anything that is
   unavailable (disconnected, not yet read, sensor missing). Static
   reference text (names, ranges, help) may still be shown.
4. **Plain language.** Write for homeowners; keep installer detail one
   tap or click away.

## Layout and controls

Rolled out screen by screen, starting with the control screen
(`heatpump_params_screen.cpp`). When you touch a screen, bring it in line
rather than matching the surrounding legacy layout.

- **Modal actions go in a bottom action bar**, full width, close to the
  control the user just used. No Save or confirm in a top corner.
- **Cancel on the left, Save or confirm on the right.**
- **The primary action stands out, dismiss is quiet.** Save is a filled
  accent button; Cancel is a ghost or outline button. Leave space between
  them so a slip can't hit the wrong one.
- **Buttons have words, not bare icons.** A lone check or cross is
  ambiguous, especially for irreversible writes such as technician
  parameters.
- **Dismissing never commits.** Closing, backing out or tapping outside
  discards. Only an explicit Save commits.
- **Button labels are never clipped.** A button grows, or its label
  wraps, to fit the longest language (FR and ES run longer). Check every
  dialog button in all three languages.
- **A dialog never runs off the screen.** When its content in the
  longest language is taller than the window (720 × 1280 touch screen,
  or the browser viewport), the dialog body scrolls, opens at the title,
  and its buttons stay reachable. Check the longest state in FR and ES.
- **Touch targets are at least 60 px tall on the touch screen.**
- **Web touch targets are at least 44 CSS px** (buttons, icon buttons,
  inputs) in `pointer: coarse` layouts, the same size used across the
  page. The 60 px device rule does not carry over to the web UI.
- **Web lists stack instead of scrolling sideways.** A list of items with
  several facts each (clients, sensors, events) is one stacked row per
  item at every width: the name and a status badge on top, details muted
  below, the row action on the right, vertically centred. No multi-column
  tables that need horizontal scrolling on a phone.
- **Names wrap; they are never cut off with an ellipsis.** The end of a
  name is often what tells two items apart, and a phone cannot hover to
  reveal it.
- **Hover is a bonus, not the only way in.** Tooltips may add detail
  (such as a full timestamp), but anything a user needs on a phone must
  be visible without hovering.
- **A message stays up long enough to read (web).** Error and
  explanation toasts last at least 60 ms per character, and a click or
  tap dismisses them.
- **A row action's errors stay in its row (web).** A failed or delayed
  action on a list row (such as a report or a download) shows its message
  under that row with Try again and Dismiss, and the message stays until
  one of those is used. No toast or dialog for it, and nothing it opened
  elsewhere (such as a new tab) is left showing a stale state.

## Unavailable and disconnected states

- **Say it once, at screen level.** One banner per screen (for example
  "Heat pump not connected"), not a note in every widget or dialog.
- **Disconnected is red text with a warning icon** (`⚠ Heat pump not
  connected`) in the error colour, the same on every screen and on both
  interfaces.
- **A controller-wide condition is shown everywhere.** A condition that
  isn't tied to one screen (such as damaged settings memory) gets a
  status-bar icon on every device screen, a full banner on Home and at
  the top of the Settings list, and a banner on every web page,
  including the sign-in pages. Banners stack in a fixed order: the
  controller condition, then Demo mode, then the heat pump fault or
  disconnected banner.
- **Make controls view-only instead of failing.** If an action can't
  succeed (a write while disconnected), hide or disable it rather than
  letting the user try and then showing an error.
- **A control the controller can't perform in its current setup is
  view-only, with the reason shown under it.** Keep showing the current
  value, explain in plain words, and say what to do instead. Tapping it
  repeats the explanation; it never pretends to act.
- **A failed write always shows an error.** Never show a success message
  or change the displayed state before the controller confirms the write.
- Every new view needs a design for: loading, empty, disconnected,
  active fault, and demo mode.

## Wording

- Every user-facing string goes through i18n (`main/i18n/`, `i18n.h`) in
  **English, French and Spanish**. Check layouts in FR and ES: they run
  longer than EN.
- Plain, natural wording, not the OEM's terse labels ("Water temperature
  difference too large", not "Temp. difference too large PT."). Don't
  abbreviate words to make them fit; change the layout instead.
- **Menu paths quote the exact menu labels**, joined with `→`
  ("Settings → Security → Show One-Time Code"). Build them from the
  label strings where practical, so a rename can't leave stale text.
  `›` is not in the device fonts.
- **A download that contains secrets says so next to its button**, in
  plain words: what is in it (WiFi password, sign-in keys) and who it is
  safe to share with.
- **Don't name a cause the controller hasn't confirmed.** State the
  condition ("Settings memory damaged"), not a guess at why ("power
  cut").
- Canadian spelling ("cancelled", "colour"), but prefer words that read
  naturally in both Canada and the US ("support site", not "support
  centre").
- Event names describe what the user should know, not the internal
  mechanism, and must not imply a follow-up event that doesn't exist.
- Times follow the device time zone and the user's 12/24 h setting.
- **Short dates add the year when it isn't the current year** ("Dec 5",
  but "Dec 5, 2025"). A date without a year must never be ambiguous.
- **Diagnostic records get plain titles.** Register numbers, raw values
  and protocol results go on the detail line, with the result in words.
- **Unit fault codes show as `(P06) Label`; anything the controller
  defines itself shows its label only.** Conditions the controller
  detects (such as a lockout or freeze protection) are not unit fault
  codes, so they get no code in brackets and no troubleshooting link.
  API names (`snake_case`) never appear in either interface.
- **Don't show users a detection that hasn't been verified on a real
  unit.** It can feed diagnostics (captures, the API, tools) but must
  not appear as a state, banner or event of its own until it is
  verified. That includes showing up as the detail line of another
  event (such as a capture or bookkeeping record). Where it already
  appears in existing text, use a plain label that states the
  condition, not its cause.
- **An event's title must fit every detail it can carry.** A title
  that says "problem" or "error" is only used for unit faults; a
  normal operating condition (such as freeze protection) or the end of
  one never appears under it.
- **Label what data is available in plain words.** When what a user can
  get depends on what the controller kept, say what they get
  ("Second-by-second data", "30-second history only", "No report:
  history from then is no longer kept"), never storage or API terms
  (capture, ledger, retention, pre/post window).

## Colour, type and icons

- **Web**: CSS variables `--cp-*` at the top of `index.html`, light and
  dark themes (`data-theme`, following `prefers-color-scheme`). Accent is
  Arctic crimson (`#b11f4b` light, `#fd8ea1` dark). Use the variables;
  never hard-code colours.
- **Amber warnings on the web use an amber border, tint and icon with
  normal text colour.** Amber text on the light theme fails contrast.
- **Red is for a fault or something already lost; amber is for a
  caution.** A notice that says "be careful before you do this" is
  amber, even when the risk is serious. Notices that caution about the
  same action use the same colour.
- **Touch screen**: `UI_COLOR_*` in `main/ui_common.h`. Use these
  constants; never call `lv_color_hex` inline in a screen.
- **Severity colours** (success, warning, error) mean the same thing on
  both interfaces. Event tones in the web UI (`eventTones`) mirror
  `event_log_screen.cpp`; change both together.
- **Glyphs**: the device fonts are subset. New characters (degree sign,
  accented letters, symbols) need the fonts regenerated with
  `main/fonts/regen_*.ps1`. Check screenshots for missing-glyph boxes.
- Respect `prefers-reduced-motion` on the web UI.

## Testability (touch screen)

- Tag widgets with `lv_obj_set_user_data()` string tags so tests can find
  them by tag rather than by label text.

## Reviewing a UI change

Every UI change comes with before and after screenshots:

- Touch screen: `/api/screenshot` from the dev controller. Touch
  screenshots must include any open dialog (the LVGL top layer).
- Web UI: Playwright, light and dark theme, desktop width and phone width
  (`max-width: 520px`).
- At least one non-English language for any new or changed text.

Check alignment, clipping, overflow, contrast, touch target size, units,
`--` for missing values, and consistency with neighbouring screens and
the other interface.

## Known gaps

These are existing inconsistencies. Fix them as their own tasks, not as
part of unrelated work.

- **Two palettes.** The web UI uses the Arctic crimson brand palette;
  the touch screen uses a navy and cyan palette (`UI_COLOR_ACCENT`
  `#00d4ff`). Decide whether the device should adopt the brand accent.
- **Two device palettes.** `main/settings/settings_common.h` defines its
  own `COLOR_*` set, which differs slightly from `UI_COLOR_*` (for
  example success `#4caf50` vs `#4ade80`, error `#f44336` vs `#ef4444`).
  The settings screens should use the shared constants.
- **Action bar rollout.** Only some dialogs use the bottom action bar so
  far.
- **Paired clients differ.** The web Integrations list shows when each
  client was paired; the touch screen's list shows only access and last
  use. The device row should gain the paired date.
- **Fault event wording differs.** The device says "Error" where the web
  UI says "Problem" ("Repeated Error, Less Detail Saved" vs "Repeated
  problem, less detail saved"; "Error Cleared" vs "Problem cleared"),
  and the device's fallback detail for an unknown fault ("Error N") is
  not translated.
- **The web UI is English only.** The touch screen ships EN/FR/ES, but
  the web UI hard-codes English. Device text that points to a web page
  ("Settings → System") therefore names a translated label that the
  web page doesn't show in FR or ES.
- **Home bottom strip overlaps in French.** On the device Home screen
  the Running / Starts / Discharge strip runs together in FR
  ("24 minDémarrages 0/hRefoulement").
- **Web icon buttons in dark theme.** Outlined icon buttons (such as the
  paired-client remove button) and neutral badges have almost no visible
  edge or fill on dark cards.
