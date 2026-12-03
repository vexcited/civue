#include "internal.h"

#include <civue/ui.h>

#ifdef __APPLE__
constexpr bool MAC = true;
#else
constexpr bool MAC = false;
#endif

#ifdef _WIN32
constexpr bool WINDOWS = true;
#else
constexpr bool WINDOWS = false;
#endif

static civue__edit make(civue__edit_op op, civue__edit_unit unit, bool forward,
                        bool extend) {
  return (civue__edit){
    .op = op, .unit = unit, .forward = forward, .extend = extend};
}

static civue__edit move(civue__edit_unit unit, bool forward, bool extend) {
  return make(EDIT_MOVE, unit, forward, extend);
}

static civue__edit erase(civue__edit_unit unit, bool forward) {
  return make(EDIT_DELETE, unit, forward, false);
}

static civue__edit kill(civue__edit_unit unit, bool forward) {
  civue__edit e = erase(unit, forward);
  e.kill = true;
  return e;
}

static civue__edit op(civue__edit_op o) {
  return make(o, EDIT_CHAR, false, false);
}

// cocoa's standard bindings, as chromium takes them on a mac.
static civue__edit mac(u32 key, u8 mods) {
  bool shift = mods & CIVUE_MOD_SHIFT;
  u8 rest = mods & (u8)~CIVUE_MOD_SHIFT;
  bool plain = !rest, alt = rest == CIVUE_MOD_ALT, cmd = rest == CIVUE_MOD_CMD,
       ctrl = rest == CIVUE_MOD_CTRL;

  switch (key) {
    case CIVUE_KEY_LEFT:
    case CIVUE_KEY_RIGHT: {
      bool forward = key == CIVUE_KEY_RIGHT;
      return plain ? move(EDIT_CHAR, forward, shift)
             : alt ? move(EDIT_WORD, forward, shift)
             : cmd ? move(EDIT_LINE_EDGE, forward, shift)
                   : op(EDIT_NONE);
    }
    case CIVUE_KEY_UP:
    case CIVUE_KEY_DOWN: {
      bool forward = key == CIVUE_KEY_DOWN;
      return plain ? move(EDIT_LINE, forward, shift)
             : alt ? move(EDIT_NEXT_PARAGRAPH_EDGE, forward, shift)
             : cmd ? move(EDIT_DOC_EDGE, forward, shift)
                   : op(EDIT_NONE);
    }
    case CIVUE_KEY_HOME:
    case CIVUE_KEY_END:
      if (!plain) {
        return op(EDIT_NONE);
      }
      return make(shift ? EDIT_MOVE : EDIT_SCROLL, EDIT_DOC_EDGE,
                  key == CIVUE_KEY_END, shift);
    case CIVUE_KEY_PAGE_UP:
    case CIVUE_KEY_PAGE_DOWN: {
      bool forward = key == CIVUE_KEY_PAGE_DOWN;
      return plain ? make(shift ? EDIT_MOVE : EDIT_SCROLL, EDIT_PAGE, forward,
                          shift)
             : alt ? move(EDIT_PAGE, forward, shift)
                   : op(EDIT_NONE);
    }
    case CIVUE_KEY_BACKSPACE:
      return plain || ctrl ? erase(EDIT_CHAR, false)
             : alt         ? kill(EDIT_WORD, false)
             : cmd         ? kill(EDIT_LINE_EDGE, false)
                           : op(EDIT_NONE);
    case CIVUE_KEY_DELETE:
      return plain || ctrl ? erase(EDIT_CHAR, true)
             : alt         ? kill(EDIT_WORD, true)
                           : op(EDIT_NONE);
  }

  if (cmd) {
    switch (key) {
      case 'a':
        return op(shift ? EDIT_NONE : EDIT_SELECT_ALL);
      case 'c':
        return op(shift ? EDIT_NONE : EDIT_COPY);
      case 'x':
        return op(shift ? EDIT_NONE : EDIT_CUT);
      case 'v':
        return op(EDIT_PASTE);
    }
  }

  // the bindings of emacs every text view of a mac has.
  if (ctrl) {
    switch (key) {
      case 'a':
      case 'e':
        return move(EDIT_PARAGRAPH_EDGE, key == 'e', shift);
      case 'b':
      case 'f':
        return move(EDIT_CHAR, key == 'f', shift);
      case 'p':
      case 'n':
        return move(EDIT_LINE, key == 'n', shift);
      case 'v':
        return move(EDIT_PAGE, true, shift);
      case 'h':
        return erase(EDIT_CHAR, false);
      case 'd':
        return erase(EDIT_CHAR, true);
      case 'k':
        return kill(EDIT_PARAGRAPH_EDGE, true);
      case 'y':
        return op(EDIT_YANK);
      case 't':
        return op(EDIT_TRANSPOSE);
    }
  }

  return op(EDIT_NONE);
}

// chromium's on windows and linux, control being the command key there.
static civue__edit pc(u32 key, u8 mods) {
  bool shift = mods & CIVUE_MOD_SHIFT;
  u8 rest = mods & (u8)~CIVUE_MOD_SHIFT;
  bool plain = !rest, ctrl = rest == CIVUE_MOD_CMD;

  if (!plain && !ctrl) {
    return op(EDIT_NONE);
  }

  switch (key) {
    case CIVUE_KEY_LEFT:
    case CIVUE_KEY_RIGHT:
      return move(ctrl ? EDIT_WORD : EDIT_CHAR, key == CIVUE_KEY_RIGHT, shift);
    case CIVUE_KEY_UP:
    case CIVUE_KEY_DOWN:
      return move(ctrl ? EDIT_PARAGRAPH : EDIT_LINE, key == CIVUE_KEY_DOWN,
                  shift);
    case CIVUE_KEY_HOME:
    case CIVUE_KEY_END:
      return move(ctrl ? EDIT_DOC_EDGE : EDIT_LINE_EDGE, key == CIVUE_KEY_END,
                  shift);
    case CIVUE_KEY_PAGE_UP:
    case CIVUE_KEY_PAGE_DOWN:
      return plain ? move(EDIT_PAGE, key == CIVUE_KEY_PAGE_DOWN, shift)
                   : op(EDIT_NONE);
    case CIVUE_KEY_BACKSPACE:
    case CIVUE_KEY_DELETE: {
      bool forward = key == CIVUE_KEY_DELETE;
      if (plain) {
        return forward && shift ? op(EDIT_CUT) : erase(EDIT_CHAR, forward);
      }
      // only linux erases to the line's edge.
      return erase(shift && !WINDOWS ? EDIT_LINE_EDGE : EDIT_WORD, forward);
    }
    case CIVUE_KEY_INSERT:
      return ctrl && !shift   ? op(EDIT_COPY)
             : plain && shift ? op(EDIT_PASTE)
                              : op(EDIT_NONE);
  }

  if (ctrl) {
    switch (key) {
      case 'a':
        return op(shift ? EDIT_NONE : EDIT_SELECT_ALL);
      case 'c':
        return op(shift ? EDIT_NONE : EDIT_COPY);
      case 'x':
        return op(shift ? EDIT_NONE : EDIT_CUT);
      case 'v':
        return op(EDIT_PASTE);
    }
  }

  return op(EDIT_NONE);
}

civue__edit civue__edit_of(u32 key, u8 mods) {
  return MAC ? mac(key, mods) : pc(key, mods);
}

static u32 paragraph_start(const char *s, u32 at) {
  while (at > 0 && s[at - 1] != '\n') {
    at--;
  }
  return at;
}

static u32 paragraph_end(const char *s, usize n, u32 at) {
  while (at < n && s[at] != '\n') {
    at++;
  }
  return at;
}

u32 civue__edit_stop(const char *s, usize n, civue__edit e, u32 at) {
  switch (e.unit) {
    case EDIT_CHAR:
      return e.forward ? civue__char_next(s, n, at)
                       : civue__char_prev(s, n, at);
    case EDIT_WORD:
      return e.forward ? civue__word_next(s, n, at, WINDOWS)
                       : civue__word_prev(s, n, at);
    case EDIT_NEXT_PARAGRAPH_EDGE:
      // a character on first, cocoa's.
      at = e.forward ? MIN(at + 1, (u32)n) : at ? at - 1 : 0;
      [[fallthrough]];
    case EDIT_LINE_EDGE:
    case EDIT_PARAGRAPH_EDGE:
      return e.forward ? paragraph_end(s, n, at) : paragraph_start(s, at);
    case EDIT_LINE:
    case EDIT_PAGE:
    case EDIT_PARAGRAPH:
    case EDIT_DOC_EDGE:
      break;
  }
  return e.forward ? (u32)n : 0;
}

u32 civue__edit_past_edge(civue__edit e, u32 at, usize n) {
  // on windows the caret stays where it is.
  return WINDOWS ? at : e.forward ? (u32)n : 0;
}

static bool to_boundary(civue__edit_unit u) {
  return u == EDIT_LINE_EDGE || u == EDIT_PARAGRAPH_EDGE ||
         u == EDIT_NEXT_PARAGRAPH_EDGE || u == EDIT_DOC_EDGE;
}

void civue__edit_move(civue__edit e, u32 *anchor, u32 *focus,
                      civue__edit_stops *stop, void *ctx) {
  u32 lo = MIN(*anchor, *focus), hi = MAX(*anchor, *focus);
  bool range = lo != hi;

  if (!e.extend && range && e.unit == EDIT_CHAR) {
    *anchor = *focus = e.forward ? hi : lo;
    return;
  }

  // a mac grows a selection to a boundary, whichever end it was made from.
  if (MAC && e.extend && range && to_boundary(e.unit)) {
    *anchor = e.forward ? lo : hi;
    *focus = e.forward ? hi : lo;
  }

  u32 from = *focus;

  // a mac's selection has no direction, it goes on from the end it moves to.
  if (MAC && !e.extend && range && e.unit != EDIT_WORD) {
    from = e.forward ? hi : lo;
  }

  u32 to = stop(ctx, e, from);

  // a mac's selection by words stops where it started before crossing it.
  if (MAC && e.extend && e.unit == EDIT_WORD && *focus != *anchor &&
      (*focus < *anchor) != (to <= *anchor)) {
    to = *anchor;
  }

  *focus = to;
  if (!e.extend) {
    *anchor = to;
  }
}

void civue__edit_span(civue__edit e, u32 anchor, u32 focus, const char *s,
                      usize n, civue__edit_stops *stop, void *ctx, u32 *from,
                      u32 *to) {
  if (anchor != focus) {
    *from = MIN(anchor, focus);
    *to = MAX(anchor, focus);
    return;
  }

  u32 end = e.unit == EDIT_CHAR && !e.forward ? civue__char_erased(s, n, focus)
                                              : stop(ctx, e, focus);

  // at a line's edge the break goes, blink's.
  if (end == focus && to_boundary(e.unit)) {
    end =
      e.forward ? civue__char_next(s, n, focus) : civue__char_prev(s, n, focus);
  }

  *from = MIN(focus, end);
  *to = MAX(focus, end);
}

static civue_bytes killed;

void civue__edit_kill(const char *s, usize n) {
  if (!n) {
    return;
  }
  killed.len = 0;
  buf_put(&killed, s, n);
}

const char *civue__edit_killed(usize *n) {
  *n = killed.len;
  return (const char *)killed.v;
}

bool civue__edit_transpose(const char *s, usize n, u32 at, u32 *from, u32 *to,
                           civue_bytes *out) {
  at = MIN(at, (u32)n);

  // at the end of a paragraph the two before the caret swap.
  u32 next = at < n && s[at] != '\n' ? civue__char_next(s, n, at) : at;
  u32 mid = civue__char_prev(s, n, next);

  if (mid == next || !mid) {
    return false;
  }

  u32 first = civue__char_prev(s, n, mid);

  if (memchr(s + first, '\n', next - first)) {
    return false;
  }

  out->len = 0;
  buf_put(out, s + mid, next - mid);
  buf_put(out, s + first, mid - first);
  *from = first;
  *to = next;
  return true;
}
