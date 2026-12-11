#include "library_paging.h"
#include "journey.h"

typedef enum { GAMES_SAVED, JOURNEY_WON, JOURNEY_RETRY, JOURNEY_ATTEMPTS } GamesView;

/* Retained Games browser. The library, not this view, owns durable records. */
typedef struct {
  GameLibraryEntry entry;
  bool hot_only;
  GameAttemptId family;
  unsigned attempts, setbacks;
} GamesRow;

typedef struct {
  GamesView view, return_view;
  GameAttemptId family_filter;
  GamesRow *rows;
  size_t count, capacity, selected, scroll;
  StoreStatus scan_status;
  bool incomplete, modal_owned, preview_valid, scanning, detail_open;
  GameLibraryScanCursor scanner;
  SessionState preview;
  GameLibraryRecord detail_record;
  bool detail_record_valid;
  GameAttemptId focus_after_scan;
  bool detail_after_scan;
  int focus; /* 0: rows, 1: primary action, 2: Back */
} GamesBrowser;

static GamesBrowser games_browser;
static const Gfx *games_browser_window;

/* Consent to abandon an interrupted Replay's marker is transient. A stale
   choice must never authorize a different saved game or pending attempt. */
typedef struct {
  bool armed;
  AppModalBinding binding;
  GameReplayIntent intent;
  TextKey prompt;
} GamesReplayConflict;

static GamesReplayConflict games_replay_conflict;
/* A deferred replacement choice must also match the departing hot slot.
   No record or profile is copied into this transient confirmation token. */
typedef struct {
  AppModalAction action;
  AppModalBinding binding;
  bool daily;
  GameAttemptId departing_id;
  uint64_t departing_revision;
  bool departing_present, departing_retained;
  GameReplayIntent pending_intent;
} GamesReplayGate;

static GamesReplayGate games_replay_gate;

typedef struct {
  AppModalAction action;
  AppModalBinding binding;
  GameAttemptId departing_id;
  uint64_t departing_revision;
  bool daily, target_daily, hot_only, departing_present, departing_retained;
} GamesLoadGate;
static GamesLoadGate games_load_gate;

/* A terminal attempt already has its durable outcome. Only an active,
   started, unsaved attempt needs confirmation before loading another game. */
static bool games_browser_load_keep_required(
    const ProfileSlot *departing, bool same_attempt) {
  return !same_attempt && journey_slot_needs_keep(departing);
}


/* A library modal binds the selected record, not its position in a list. */
static bool games_browser_modal_binding(Persistence *p, UI *ui,
                                        AppModalBinding *out) {
  if (!p || !p->enabled || !ui || !out ||
      ui->screen != APP_SCREEN_GAMES || games_browser.scanning ||
      games_browser.selected >= games_browser.count) return false;
  const GameLibraryEntry *entry =
      &games_browser.rows[games_browser.selected].entry;
  if (!game_attempt_id_valid(entry->id)) return false;
  *out = ui_modal_current_binding(p, ui);
  out->key_hi = entry->id.high;
  out->key_lo = entry->id.low;
  out->revision = entry->revision;
  return true;
}


typedef struct {
  SDL_Rect title, subtitle, list, detail, primary, back, replay, remove;
  SDL_Rect tabs[3];
  SDL_Rect page_previous, page_next, page_label;
  int row_height, visible;
  bool side_by_side;
} GamesBrowserLayout;

static GamesBrowserLayout games_browser_layout(const Gfx *gfx) {
  GamesBrowserLayout layout;
  memset(&layout,0,sizeof(layout));
  GeometryLibrary mobile;
  if (gfx->mobile_layout && geometry_mobile_library(gfx->width,gfx->height,&mobile)) {
#define MOBILE_RECT(field) layout.field=sdl_rect(mobile.field)
    MOBILE_RECT(title);MOBILE_RECT(subtitle);MOBILE_RECT(list);MOBILE_RECT(detail);
    MOBILE_RECT(primary);MOBILE_RECT(back);MOBILE_RECT(replay);MOBILE_RECT(remove);
    MOBILE_RECT(page_previous);MOBILE_RECT(page_next);MOBILE_RECT(page_label);
#undef MOBILE_RECT
    layout.row_height=mobile.row_height;layout.visible=mobile.visible;
    layout.side_by_side=mobile.side_by_side;
    for (int i=0;i<3;++i) {
      int gap=6,width=(layout.subtitle.w-2*gap)/3;
      layout.tabs[i]=(SDL_Rect){layout.subtitle.x+i*(width+gap),layout.subtitle.y,width,layout.subtitle.h};
    }
    return layout;
  }

  int margin = gfx->width < 640 ? 12 : 24;
  int width = gfx->width - margin*2;
  int max_width = gfx->width >= 1600 ? 1480 : 1240;
  if (width > max_width) width = max_width;
  int x = (gfx->width - width)/2;
  int header_y = gfx->height < 520 ? 51 : 69;
  layout.title = (SDL_Rect){x,header_y,width,39};
  layout.subtitle = (SDL_Rect){x,header_y + 42,width,38};
  int action_gap = 8, button_height = 44;
  bool compact_actions = width < 760;
  int action_space = compact_actions ? 2*button_height + action_gap
                                     : button_height;
  int buttons_y = gfx->height - margin - action_space;
  int content_y = header_y + 83;
  int content_h = buttons_y - content_y - 12;
  if (content_h < 105) content_h = 105;
  layout.side_by_side = width >= 860 && content_h >= 320;
  if (layout.side_by_side) {
    int space = 14;
    int left_width = (width-space)*44/100;
    layout.list = (SDL_Rect){x,content_y,left_width,content_h};
    layout.detail = (SDL_Rect){x+left_width+space,content_y,
                                width-left_width-space,content_h};
  } else {
    int detail_h = content_h*40/100;
    if (detail_h < 86) detail_h = 86;
    if (detail_h > 206) detail_h = 206;
    int list_h = content_h-detail_h-10;
    if (list_h < 48) list_h = 48;
    layout.list = (SDL_Rect){x,content_y,width,list_h};
    layout.detail = (SDL_Rect){x,content_y+list_h+10,width,detail_h};
  }
  /* Paging uses spare list height; the existing preview bounds stay intact. */
  layout.list.h -= 42;
  int pager_w = layout.list.w;
  int label_w = pager_w > 500 ? 132 : 98;
  int pager_gap = 6;
  int button_w = (pager_w - label_w - pager_gap * 2) / 2;
  int pager_y = layout.list.y + layout.list.h + 5;
  layout.page_previous = (SDL_Rect){layout.list.x, pager_y, button_w, 32};
  layout.page_label = (SDL_Rect){layout.list.x + button_w + pager_gap,
                                 pager_y, label_w, 32};
  layout.page_next = (SDL_Rect){layout.page_label.x + label_w + pager_gap,
                                pager_y, pager_w - button_w - label_w -
                                pager_gap * 2, 32};
  layout.row_height = gfx->height < 550 ? 51 : 64;
  layout.visible = layout.list.h / layout.row_height;
  if (layout.visible < 1) layout.visible = 1;
  int gap = width < 640 ? 6 : 10;
  if (compact_actions) {
    int half = (width-gap)/2;
    layout.back = (SDL_Rect){x,buttons_y,half,button_height};
    layout.primary = (SDL_Rect){x+half+gap,buttons_y,
                                 width-half-gap,button_height};
    layout.replay = (SDL_Rect){x,buttons_y+button_height+action_gap,
                                half,button_height};
    layout.remove = (SDL_Rect){x+half+gap,
                                buttons_y+button_height+action_gap,
                                width-half-gap,button_height};
  } else {
    int bw = (width-gap*3)/4;
    layout.back = (SDL_Rect){x,buttons_y,bw,button_height};
    layout.primary = (SDL_Rect){x+bw+gap,buttons_y,bw,button_height};
    layout.replay = (SDL_Rect){x+(bw+gap)*2,buttons_y,bw,button_height};
    layout.remove = (SDL_Rect){x+(bw+gap)*3,buttons_y,
                                width-(bw+gap)*3,button_height};
  }
  for (int i=0;i<3;++i) {
    int gap=6, width=(layout.subtitle.w-2*gap)/3;
    layout.tabs[i]=(SDL_Rect){layout.subtitle.x+i*(width+gap),layout.subtitle.y,width,layout.subtitle.h};
  }
  return layout;
}

static SDL_Rect games_browser_row_rect(GamesBrowserLayout layout, int row) {
  return (SDL_Rect){layout.list.x, layout.list.y + row * layout.row_height,
                     layout.list.w, layout.row_height};
}

static bool games_browser_push(const GameLibraryEntry *entry, bool hot) {
  if (games_browser.count == games_browser.capacity) {
    if (games_browser.capacity > SIZE_MAX / (2u * sizeof(GamesRow)))
      return false;
    size_t capacity = games_browser.capacity ? games_browser.capacity * 2u : 32u;
    GamesRow *rows = (GamesRow *)realloc(games_browser.rows,
                                         capacity * sizeof(GamesRow));
    if (!rows) return false;
    games_browser.rows = rows;
    games_browser.capacity = capacity;
  }
  games_browser.rows[games_browser.count++] = (GamesRow){.entry=*entry,.hot_only=hot};
  return true;
}

static bool games_browser_scan_entry(const GameLibraryEntry *entry, void *ctx) {
  (void)ctx;
  return games_browser_push(entry, false);
}

static int games_browser_row_cmp(const void *lhs, const void *rhs) {
  const GamesRow *a = (const GamesRow *)lhs;
  const GamesRow *b = (const GamesRow *)rhs;
  bool a_active = a->entry.result.status == SESSION_ACTIVE;
  bool b_active = b->entry.result.status == SESSION_ACTIVE;
  if (a_active != b_active) return a_active ? -1 : 1;
  uint64_t at = a->entry.finished_utc ? a->entry.finished_utc :
                a->entry.updated_utc;
  uint64_t bt = b->entry.finished_utc ? b->entry.finished_utc :
                b->entry.updated_utc;
  if (at != bt) return at > bt ? -1 : 1;
  if (a->entry.id.high != b->entry.id.high)
    return a->entry.id.high > b->entry.id.high ? -1 : 1;
  if (a->entry.id.low != b->entry.id.low)
    return a->entry.id.low > b->entry.id.low ? -1 : 1;
  return 0;
}

static void games_browser_add_hot(const ProfileSlot *slot) {
  if (!slot || !slot->present || !game_attempt_id_valid(slot->attempt_id))
    return;
  for (size_t i = 0; i < games_browser.count; ++i)
    if (game_attempt_id_equal(games_browser.rows[i].entry.id,
                              slot->attempt_id)) {
      if (!slot->value.explicitly_saved) games_browser.rows[i].hot_only=true;
      return;
    }
  GameLibraryEntry entry;
  memset(&entry, 0, sizeof(entry));
  entry.id = slot->attempt_id;
  entry.status = STORE_OK;
  entry.previous_status = STORE_NOT_FOUND;
  entry.kind = GAME_RECORD_EXACT;
  entry.revision = slot->revision;
  const SessionState *s = &slot->value.session;
  entry.result.seed = s->game.seed;
  entry.result.generator_revision = s->game.generator_revision;
  entry.result.difficulty = s->game.difficulty;
  entry.result.mode = s->mode;
  entry.result.status = s->status;
  entry.result.assisted = slot->value.assisted;
  entry.result.elapsed_ms = s->elapsed_ms;
  entry.result.is_daily = s->is_daily;
  entry.result.daily_year = (uint16_t)s->daily_year;
  entry.result.daily_month = (uint8_t)s->daily_month;
  entry.result.daily_day = (uint8_t)s->daily_day;
  entry.result.attempt_id = slot->attempt_id;
  if (!games_browser_push(&entry, true)) games_browser.incomplete = true;
}

static void games_browser_preview_selected(const Persistence *p) {
  games_browser.preview_valid = false;
  games_browser.detail_record_valid = false;
  if (!p || !p->enabled || games_browser.selected >= games_browser.count)
    return;
  const GamesRow *row = &games_browser.rows[games_browser.selected];
  if (row->entry.status != STORE_OK ||
      row->entry.kind != GAME_RECORD_EXACT) return;
  if (row->hot_only) {
    const ProfileSlot *slots[2] = {&p->profile.normal, &p->profile.daily};
    for (int i = 0; i < 2; ++i) {
      if (slots[i]->present && game_attempt_id_equal(
              slots[i]->attempt_id, row->entry.id)) {
        games_browser.preview = slots[i]->value.session;
        games_browser.preview_valid = true;
        return;
      }
    }
    return;
  }
  GameLibraryRecord record;
  if (game_library_load(p->profile_directory, row->entry.id,
                        &record) == STORE_OK) {
    games_browser.detail_record = record;
    games_browser.detail_record_valid = true;
    if (record.kind == GAME_RECORD_EXACT) {
      games_browser.preview = record.exact.session;
      games_browser.preview_valid = true;
    }
  }
}

static void games_browser_ensure_visible(const Gfx *gfx);

static bool games_browser_focus_attempt(const Persistence *p, Gfx *gfx,
                                        GameAttemptId id, bool open_detail) {
  for (size_t index = 0; index < games_browser.count; ++index) {
    const GamesRow *row = &games_browser.rows[index];
    if (!game_attempt_id_equal(row->entry.id, id)) continue;
    games_browser.selected = index;
    games_browser.detail_open = false;
    games_browser.focus = 0;
    games_browser_preview_selected(p);
    games_browser_ensure_visible(gfx);
    if (open_detail && row->entry.status == STORE_OK &&
        row->entry.result.status != SESSION_ACTIVE &&
        (row->entry.kind == GAME_RECORD_LEGACY_SUMMARY ||
         games_browser.preview_valid)) {
      games_browser.detail_open = true;
      games_browser.focus = 2;
    }
    return games_browser.detail_open || !open_detail;
  }
  return false;
}

static bool journey_home_scan_entry(const GameLibraryEntry *entry, void *context) {
  (void)context;
  if(entry->status==STORE_OK && entry->result.status==SESSION_WON &&
      (!journey_home_summary.available || entry->finished_utc>journey_home_summary.latest_utc)) {
    journey_home_summary.latest=entry->result;journey_home_summary.latest_utc=entry->finished_utc;
    journey_home_summary.available=true;
  }
  return true;
}

static bool journey_home_pump(Persistence *p,UI *ui) {
  if(!p->enabled || ui->screen!=SCR_TITLE) {
    if(journey_home_summary.scanning) { game_library_scan_close(&journey_home_summary.cursor);journey_home_summary.scanning=false;journey_home_dirty=true; }
    return false;
  }
  if(journey_home_dirty && !journey_home_summary.scanning) {
    journey_home_dirty=false;journey_home_summary.available=false;journey_home_summary.latest_utc=0;
    StoreStatus status=game_library_scan_begin(p->profile_directory,&journey_home_summary.cursor);
    journey_home_summary.scanning=status==STORE_OK && !journey_home_summary.cursor.finished;
  }
  if(!journey_home_summary.scanning)return false;
  bool finished=false;
  StoreStatus status=game_library_scan_step(&journey_home_summary.cursor,16,journey_home_scan_entry,NULL,&finished);
  if(finished || status!=STORE_OK) { game_library_scan_close(&journey_home_summary.cursor);journey_home_summary.scanning=false; }
  return true;
}

static void games_browser_select(Persistence *p, Gfx *gfx, size_t index);

static bool games_browser_page_enabled(const Gfx *gfx, int direction) {
  if (!gfx || games_browser.scanning || games_browser.detail_open) return false;
  GamesBrowserLayout layout = games_browser_layout(gfx);
  return library_page_enabled(games_browser.count, games_browser.selected,
                              (size_t)layout.visible, direction);
}

static void games_browser_page(Persistence *p, Gfx *gfx, int direction) {
  if (!games_browser_page_enabled(gfx, direction)) return;
  GamesBrowserLayout layout = games_browser_layout(gfx);
  size_t next = library_page_target(games_browser.count, games_browser.selected,
                                    (size_t)layout.visible, direction);
  games_browser_select(p, gfx, next);
  games_browser.focus = direction < 0 ? 5 : 6;
}

static void games_browser_ensure_visible(const Gfx *gfx) {
  GamesBrowserLayout layout = games_browser_layout(gfx);
  size_t visible = (size_t)layout.visible;
  if (games_browser.selected < games_browser.scroll)
    games_browser.scroll = games_browser.selected;
  if (games_browser.selected >= games_browser.scroll + visible)
    games_browser.scroll = games_browser.selected + 1u - visible;
}

static void games_browser_close(Persistence *p, Game *game, UI *ui) {
  games_replay_conflict = (GamesReplayConflict){0};
  games_replay_gate = (GamesReplayGate){0};
  games_load_gate = (GamesLoadGate){0};
  game_library_scan_close(&games_browser.scanner);
  bool resume = games_browser.modal_owned &&
                ui->prev_screen == SCR_PLAY;
  free(games_browser.rows);
  memset(&games_browser, 0, sizeof(games_browser));
  games_browser_window = NULL;
  (void)app_return_aux(ui);
  if (resume) {
    (void)clock_resume(ui, PAUSE_MODAL);
    (void)checkpoint_current_session(p, game, ui);
  }
}

/* Enumerate at most sixteen directory names per frame. */
static void games_browser_filter(void);

static void games_browser_finish_scan(const Persistence *p, Gfx *gfx) {
  games_replay_conflict = (GamesReplayConflict){0};
  games_replay_gate = (GamesReplayGate){0};
  games_load_gate = (GamesLoadGate){0};
  game_library_scan_close(&games_browser.scanner);
  games_browser.scanning = false;
  games_browser.incomplete = games_browser.scan_status != STORE_OK;
  if (games_browser.view==GAMES_SAVED) {
    const ProfileSlot *normal=&p->profile.normal,*daily=&p->profile.daily;
    if (normal->present && normal->value.session.status==SESSION_ACTIVE && !normal->value.explicitly_saved)
      games_browser_add_hot(normal);
    else if (daily->present && daily->value.session.status==SESSION_ACTIVE && !daily->value.explicitly_saved)
      games_browser_add_hot(daily);
  }
  qsort(games_browser.rows, games_browser.count, sizeof(GamesRow),
        games_browser_row_cmp);
  games_browser_filter();
  games_browser.selected = games_browser.scroll = 0;
  games_browser.focus = games_browser.count ? 0 : 2;
  games_browser_preview_selected(p);
  games_browser_ensure_visible(gfx);
  if (game_attempt_id_valid(games_browser.focus_after_scan)) {
    (void)games_browser_focus_attempt(p, gfx, games_browser.focus_after_scan,
                                      games_browser.detail_after_scan);
  }
}

static void games_browser_filter(void) {
  size_t count=games_browser.count;
  if (!count) return;
  GameLibraryEntry *entries=malloc(count*sizeof(*entries));
  GameAttemptId *roots=malloc(count*sizeof(*roots));
  if (!entries || !roots) { free(entries);free(roots);games_browser.incomplete=true;games_browser.count=0;return; }
  for (size_t i=0;i<count;++i) entries[i]=games_browser.rows[i].entry;
  for (size_t i=0;i<count;++i) {
    GamesRow *row=&games_browser.rows[i];
    roots[i]=journey_root(entries,count,i);row->family=roots[i];row->attempts=0;row->setbacks=0;
  }
  size_t out=0;
  for (size_t i=0;i<count;++i) {
    GamesRow row=games_browser.rows[i];
    bool active=row.entry.result.status==SESSION_ACTIVE;
    if (games_browser.view==GAMES_SAVED) {
      if (row.entry.status!=STORE_OK || (active && (row.hot_only || row.entry.explicitly_saved))) games_browser.rows[out++]=row;
      continue;
    }
    if (row.entry.status!=STORE_OK || active) continue;
    if (games_browser.view==JOURNEY_ATTEMPTS) {
      if ((game_attempt_id_equal(row.family,games_browser.family_filter) || game_attempt_id_equal(row.entry.id,games_browser.family_filter))) games_browser.rows[out++]=row;
      continue;
    }
    bool won=false;size_t representative=i;
    for (size_t j=0;j<count;++j) {
      if (entries[j].status!=STORE_OK || entries[j].result.status==SESSION_ACTIVE ||
          !game_attempt_id_equal(roots[j],row.family)) continue;
      ++row.attempts;
      if (entries[j].result.status!=SESSION_WON) ++row.setbacks;
      else if (!won) { won=true;representative=j; }
      /* Entries are newest first; retain the newest winning attempt. */
    }
    if (!won) {
      for (size_t j=0;j<i;++j)
        if (entries[j].status==STORE_OK && entries[j].result.status!=SESSION_ACTIVE &&
            game_attempt_id_equal(roots[j],row.family)) { representative=j;break; }
    }
    if (representative==i && won==(games_browser.view==JOURNEY_WON)) games_browser.rows[out++]=row;
  }
  games_browser.count=out;free(entries);free(roots);
}

/* Exercise the exact same-domain Save-and-leave predicate used by the
   Saved Games controller, including the interrupted API30 hot-slot state. */
static bool games_browser_load_keep_smoke(void) {
  ProfileSlot departing = {0};
  departing.present = true;
  departing.retained = true;
  departing.revision = 5;
  departing.value.session.mode = MODE_CLASSIC;
  departing.value.session.is_daily = false;
  departing.value.started = true;
  departing.value.explicitly_saved = false;
  departing.value.session.status = SESSION_INTERRUPTED;
  bool ok = !games_browser_load_keep_required(&departing, false);
  departing.value.session.status = SESSION_WON;
  ok = ok && !games_browser_load_keep_required(&departing, false);
  departing.value.session.status = SESSION_LOST;
  ok = ok && !games_browser_load_keep_required(&departing, false);
  departing.value.session.status = SESSION_ACTIVE;
  ok = ok && games_browser_load_keep_required(&departing, false);
  ok = ok && !games_browser_load_keep_required(&departing, true);
  departing.value.explicitly_saved = true;
  ok = ok && !games_browser_load_keep_required(&departing, false);
  departing.value.explicitly_saved = false;
  departing.value.started = false;
  ok = ok && !games_browser_load_keep_required(&departing, false);
  departing.value.started = true;
  departing.present = false;
  ok = ok && !games_browser_load_keep_required(&departing, false);
  return ok && !games_browser_load_keep_required(NULL, false);
}

static bool journey_browser_smoke(void) {
  GamesBrowser previous=games_browser;bool ok=true;
  for(int view=0;view<4;++view) {
    games_browser=(GamesBrowser){.view=(GamesView)view,.family_filter={1,1}};
    games_browser.rows=calloc(5,sizeof(GamesRow));
    if(!games_browser.rows){games_browser=previous;return false;}
    games_browser.count=games_browser.capacity=5;
    for(int i=0;i<5;++i) {
      GameLibraryEntry *e=&games_browser.rows[i].entry;
      e->status=STORE_OK;e->id=(GameAttemptId){1,(uint64_t)i+1};e->result.seed=8;
      e->result.mode=MODE_CLASSIC;e->result.difficulty=DIFFICULTY_MEDIUM;
      e->result.generator_revision=SUDOKURA_GENERATOR_REVISION;
      e->result.status=i==0?SESSION_INTERRUPTED:i==1?SESSION_LOST:i==2?SESSION_WON:SESSION_ACTIVE;
      if(i>0 && i<3)e->parent=(GameAttemptId){1,(uint64_t)i};
      if(i==3)e->explicitly_saved=true;
      if(i==4)games_browser.rows[i].hot_only=true;
    }
    games_browser_filter();
    if(view==GAMES_SAVED)ok=ok&&games_browser.count==2;
    if(view==JOURNEY_WON)ok=ok&&games_browser.count==1&&games_browser.rows[0].attempts==3&&games_browser.rows[0].setbacks==2;
    if(view==JOURNEY_RETRY)ok=ok&&games_browser.count==0;
    if(view==JOURNEY_ATTEMPTS)ok=ok&&games_browser.count==3;
    free(games_browser.rows);
  }
  games_browser=previous;return ok && games_browser_load_keep_smoke();
}

static void games_browser_change_view(Persistence *p, Gfx *gfx, GamesView view) {
  ui_modal_invalidate();
  game_library_scan_close(&games_browser.scanner);
  free(games_browser.rows);games_browser.rows=NULL;
  games_browser.count=games_browser.capacity=0;
  games_browser.selected=games_browser.scroll=0;
  games_browser.preview_valid=games_browser.detail_record_valid=false;
  games_browser.detail_open=false;games_browser.view=view;
  games_browser.focus=7+(view<3?(int)view:0);
  games_browser.scan_status=game_library_scan_begin(p->profile_directory,&games_browser.scanner);
  games_browser.scanning=games_browser.scan_status==STORE_OK && !games_browser.scanner.finished;
  if (!games_browser.scanning) games_browser_finish_scan(p,gfx);
}

static bool games_browser_scan_pump(const Persistence *p, Gfx *gfx) {
  if (!games_browser.scanning || !p || !gfx) return false;
  bool finished = false;
  games_browser.scan_status = game_library_scan_step(
      &games_browser.scanner, 16u, games_browser_scan_entry, NULL, &finished);
  if (finished || games_browser.scan_status != STORE_OK)
    games_browser_finish_scan(p, gfx);
  return true;
}

static bool games_browser_open(Persistence *p, Game *game, UI *ui, Gfx *gfx) {
  if (!p || !p->enabled || !ui || !gfx ||
      (ui->screen != SCR_TITLE && ui->screen != SCR_PLAY)) return false;
  bool from_play = ui->screen == SCR_PLAY;
  if (from_play &&
      (!ui->session_open || ui->result != RES_NONE ||
       (ui->pause_reasons & (PAUSE_FOCUS | PAUSE_END | PAUSE_HOME)) != 0))
    return false;
  bool modal_owned = false;
  if (from_play) {
    modal_owned = clock_pause(ui, PAUSE_MODAL);
    if (!checkpoint_current_session(p, game, ui)) {
      if (modal_owned) (void)clock_resume(ui, PAUSE_MODAL);
      show_toast(ui, tr(ui->language, T_SAVE_FAILED));
      return false;
    }
  }
  free(games_browser.rows);
  memset(&games_browser, 0, sizeof(games_browser));
  games_replay_conflict = (GamesReplayConflict){0};
  games_replay_gate = (GamesReplayGate){0};
  games_load_gate = (GamesLoadGate){0};
  games_browser.modal_owned = modal_owned;
  games_browser_window = gfx;
  clear_hint_preview(ui);
  games_browser.scan_status = game_library_scan_begin(
      p->profile_directory, &games_browser.scanner);
  games_browser.scanning = games_browser.scan_status == STORE_OK &&
                           !games_browser.scanner.finished;
  games_browser.focus = 2; /* Back remains available during discovery. */
  if (!games_browser.scanning) games_browser_finish_scan(p, gfx);
  (void)app_open_aux(ui, APP_SCREEN_GAMES);
  return true;
}

static bool games_browser_open_focused(Persistence *p, Game *game,
                                       UI *ui, Gfx *gfx, GameAttemptId id,
                                       bool open_detail) {
  if (!game_attempt_id_valid(id) ||
      !games_browser_open(p, game, ui, gfx)) return false;
  if (open_detail) games_browser.view=JOURNEY_ATTEMPTS;
  if (open_detail) games_browser.family_filter=id;
  games_browser.focus_after_scan = id;
  games_browser.detail_after_scan = open_detail;
  if (!games_browser.scanning &&
      !games_browser_focus_attempt(p, gfx, id, open_detail)) {
    games_browser_close(p, game, ui);
    return false;
  }
  return true;
}

static bool games_browser_save_hot(Persistence *p, bool daily) {
  if (!p || !p->enabled || persistence_activation_blocked(p)) return false;
  unsigned bit = daily ? SAVE_DIRTY_DAILY : SAVE_DIRTY_NORMAL;
  ProfileSlot *slot = daily ? &p->profile.daily : &p->profile.normal;
  if (!slot->present || !game_attempt_id_valid(slot->attempt_id) ||
      slot->revision == UINT64_MAX) return false;
  if (slot->retained) {
    if (slot->value.explicitly_saved) return (p->keep_pending_mask & bit)==0;
    GameLibraryRecord previous,record;
    if (game_library_load(p->profile_directory,slot->attempt_id,&previous)!=STORE_OK) return false;
    ProfileSlot saved=*slot;saved.value.explicitly_saved=true;++saved.revision;
    if(!game_library_make_exact_runtime(&record,saved.attempt_id,saved.revision,&saved.value,true))return false;
    record.parent=previous.parent;record.practice=previous.practice;record.result.practice=previous.practice;
    record.original_daily=previous.original_daily;record.original_daily_year=previous.original_daily_year;
    record.original_daily_month=previous.original_daily_month;record.original_daily_day=previous.original_daily_day;
    if(game_library_save_runtime(p->profile_directory,&record,&p->game_cache[daily?1:0])!=STORE_OK)return false;
    *slot=saved;save_policy_mark(&p->save_policy,bit,now_ms());
    return persistence_flush(p);
  }
  if (p->capture_failed || (p->keep_pending_mask & ~bit) != 0)
    return false; /* A different pending record must not be acknowledged. */

  bool retry_pending = (p->keep_pending_mask & bit) != 0;
  p->keep_pending_mask |= bit;
  uint64_t started = now_ms();
  save_policy_mark(&p->save_policy, bit, started);
  save_policy_record_result(&p->save_policy, STORE_IO_ERROR, started);

  ProfileSlot retained,saving=*slot;
  saving.value.explicitly_saved=true;
  if (game_library_retain_hot_slot_runtime(
          p->profile_directory, &saving, &p->game_cache[daily ? 1 : 0],
          retry_pending, &retained) != STORE_OK)
    return false;

  ProfileData candidate = p->profile;
  *(daily ? &candidate.daily : &candidate.normal) = retained;
  candidate.preferences = p->preferences;
  ProfileData disk;
  StoreStatus status = profile_load_file(p->profile_path, &disk);
  if (status != STORE_OK) return false; /* No reset over damaged storage. */

  /* A previous profile write may have renamed successfully before its
     directory-sync acknowledgement failed. Re-acknowledge the same bytes
     without rotating the last known good profile backup. */
  bool identical = profile_encoded_equal(&candidate, &disk);
  status = profile_save_runtime_file(
      p->profile_path, identical ? NULL : p->profile_backup_path,
      &candidate);
  if (status != STORE_OK ||
      profile_load_file(p->profile_path, &disk) != STORE_OK ||
      !profile_encoded_equal(&candidate, &disk))
    return false;

  p->profile = candidate;
  p->keep_pending_mask &= ~bit;
  p->game_cache[daily ? 1 : 0].valid = false;
  persistence_refresh_normal(p);
  /* The complete profile also committed preferences and recent results.
     Do not flush it a second time and rotate its backup on success. */
  save_policy_record_result(&p->save_policy, STORE_OK, now_ms());
  return true;
}

/* A retained flag is not proof that the exact live revision is durable. */
static bool games_browser_verify_departing(Persistence *p, bool daily) {
  const ProfileSlot *slot=daily?&p->profile.daily:&p->profile.normal;
  if (!slot->present || slot->value.session.status!=SESSION_ACTIVE ||
      !slot->value.explicitly_saved) return true;
  ProfileData disk;
  return slot->retained &&
      game_library_verify_retained_snapshot(p->profile_directory,slot)==STORE_OK &&
      profile_load_file(p->profile_path,&disk)==STORE_OK &&
      profile_encoded_equal(&disk,&p->profile);
}

static bool games_browser_save_departing(Persistence *p, bool daily) {
  if (!p || p->capture_failed ||
      !games_browser_save_hot(p,daily) || !persistence_flush(p) ||
      p->capture_failed || p->keep_pending_mask ||
      save_policy_dirty(&p->save_policy)) return false;
  const ProfileSlot *slot=daily?&p->profile.daily:&p->profile.normal;
  return slot->present && slot->retained && slot->value.explicitly_saved &&
      games_browser_verify_departing(p,daily);
}

static bool games_browser_save_current(Persistence *p, Game *game, UI *ui,
                                       Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      !app_play_interactions_allowed(ui)) return false;
  bool ok = stage_current_session(p, game, ui);
  if (ok) ok = games_browser_save_hot(p, ui->is_daily);
  if (ok) ok = persistence_flush(p);
  if (ok) {
    /* A visible Saved confirmation is a durable claim. Check both the full
       archive and the exact hot profile, including notes and entered digits. */
    const ProfileSlot *slot = ui->is_daily
        ? &p->profile.daily : &p->profile.normal;
    ProfileData disk;
    ok = game_library_verify_retained_snapshot(
             p->profile_directory,slot) == STORE_OK &&
         profile_load_file(p->profile_path,&disk) == STORE_OK &&
         profile_encoded_equal(&disk,&p->profile);
  }
  if (ok) {
    p->last_periodic_checkpoint_ms = now_ms();
#if defined(__ANDROID__)
    show_toast(ui, tr(ui->language, T_SAVED_LIBRARY));
#else
    show_toast(ui, tr(ui->language, T_SAVED));
#endif
    return true;
  }
  /* A failed write must not claim retained progress or clear dirty state. */
  uint64_t failed_at = now_ms();
  save_policy_mark(&p->save_policy,
                   ui->is_daily ? SAVE_DIRTY_DAILY : SAVE_DIRTY_NORMAL,
                   failed_at);
  save_policy_record_result(&p->save_policy, STORE_IO_ERROR, failed_at);
  (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);
  return false;
}

/* Daily's Home preflight also needs idempotent profile acknowledgement.
   Do not rotate the prior good copy on a repeated post-rename write. */
static bool games_browser_daily_flush_verified(Persistence *p) {
  if (!p || !p->enabled || p->capture_failed || p->keep_pending_mask ||
      persistence_activation_blocked(p)) return false;
  if (!save_policy_dirty(&p->save_policy)) return true;
  ProfileData candidate = p->profile;
  candidate.preferences = p->preferences;
  StoreStatus status = profile_save_runtime_verified(
      p->profile_path, p->profile_backup_path, &candidate);
  save_policy_record_result(&p->save_policy, status, now_ms());
  if (status == STORE_OK) p->profile.preferences = p->preferences;
  return status == STORE_OK;
}

/* One frozen profile activation; only recognized bytes may be rolled back.
   The previous live board is never published from an unacknowledged write. */
typedef struct {
  bool prepared, daily, discard_failed_save;
  AppModalBinding binding;
  ProfileData previous_disk, previous_live, candidate;
} GamesLoadActivation;
static GamesLoadActivation games_load_activation;

static bool games_browser_load_restore(Persistence *p) {
  if (!p || !games_load_activation.prepared) return false;
  StoreStatus status=profile_restore_runtime_activation(p->profile_path,
      &games_load_activation.previous_disk,&games_load_activation.candidate);
  p->load_activation_unresolved=status!=STORE_OK;
  return status==STORE_OK;
}

static bool games_browser_load_activation_offer(Persistence *p, UI *ui,
                                                 Gfx *gfx) {
  AppModalBinding current;
  if (!p || !ui || !gfx || !games_load_activation.prepared ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(current,games_load_activation.binding))
    return false;
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY,.action=APP_MODAL_LOAD_ACTIVATE_RETRY,
      .binding=current,.title=T_STORAGE_ERROR,
      .body=T_GAMES_ACTIVATE_RETRY_PROMPT,
      .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
  return ui_modal_open_request(gfx,ui,&request);
}

static bool games_browser_commit_profile(Persistence *p, Game *game,
                                         UI *ui, Gfx *gfx, bool daily,
                                         const ProfileData *candidate,
                                         bool discard_failed_save) {
  (void)game;
  AppModalBinding binding;
  if (!p || !p->enabled || !candidate || !ui || !gfx ||
      persistence_activation_blocked(p) ||
      !games_browser_modal_binding(p,ui,&binding) ||
      !profile_validate(candidate)) return false;
  const ProfileSlot *selected=daily ? &candidate->daily : &candidate->normal;
  if (!selected->present || selected->attempt_id.high!=binding.key_hi ||
      selected->attempt_id.low!=binding.key_lo ||
      selected->revision!=binding.revision) return false;
  games_load_activation=(GamesLoadActivation){
      .prepared=true,.daily=daily,.discard_failed_save=discard_failed_save,
      .binding=binding,.previous_live=p->profile,.previous_disk=p->profile,
      .candidate=*candidate};
  ProfileData disk;
  StoreStatus read_status=profile_load_file(p->profile_path,&disk);
  bool known_previous=false;
  if (read_status==STORE_OK) {
    ProfileData comparable=disk;
    /* Only explicit failed-save Discard may replace the unacknowledged
       departing domain. Other slots/preferences/results must match. */
    if (discard_failed_save) {
      const ProfileSlot *departing=daily ? &p->profile.daily : &p->profile.normal;
      GameAttemptId target_id={binding.key_hi,binding.key_lo};
      bool active=departing->present && !departing->retained &&
          departing->value.session.status==SESSION_ACTIVE &&
          !game_attempt_id_equal(departing->attempt_id,target_id);
      if (save_policy_replacement_discard_allowed(&p->save_policy,daily,
              active,p->capture_failed,p->keep_pending_mask))
        *(daily ? &comparable.daily : &comparable.normal)=*departing;
    }
    known_previous=profile_encoded_equal(&comparable,&p->profile);
    if (known_previous) games_load_activation.previous_disk=disk;
  }
  if (known_previous && profile_save_runtime_verified(
          p->profile_path,p->profile_backup_path,candidate)==STORE_OK) {
    games_load_activation.prepared=false;
    p->load_activation_unresolved=false;
    return true;
  }
  /* Restore before pumping lifecycle/Back/other saves. An unknown primary
     is left untouched and blocks unrelated profile writes until reconciled. */
  (void)games_browser_load_restore(p);
  uint64_t failed_at=now_ms();
  save_policy_mark(&p->save_policy,daily ? SAVE_DIRTY_DAILY : SAVE_DIRTY_NORMAL,
                    failed_at);
  save_policy_record_result(&p->save_policy,STORE_IO_ERROR,failed_at);
  if (!games_browser_load_activation_offer(p,ui,gfx))
    show_toast(ui,tr(ui->language,T_SAVE_FAILED));
  return false;
}

/* Preserve a departing Daily before selecting a different original. */
static bool games_browser_retain_daily_for_rollover(Persistence *p) {
  if (!p || !p->enabled || !persistence_flush(p)) return false;
  ProfileSlot *slot = &p->profile.daily;
  if (!slot->present) return true;
  if (!game_attempt_id_valid(slot->attempt_id)) return false;
  if (!slot->retained && !games_browser_save_hot(p, true)) return false;
  if (!games_browser_verify_departing(p,true)) return false;
  GameLibraryRecord saved;
  if (game_library_load(p->profile_directory, slot->attempt_id, &saved) != STORE_OK)
    return false;
  return saved.kind == GAME_RECORD_EXACT &&
         saved.revision >= slot->revision &&
         saved.exact.session.is_daily &&
         saved.result.status == slot->value.session.status;
}

/* Daily selection retains one frozen activation until a verified commit or
   recognized rollback. All IO remains on the SDL owner and uses profile.c. */
typedef struct {
  bool active, prepared;
  AppModalBinding binding;
  GameAttemptId target_id;
  uint64_t target_revision;
  int year, month, day;
  ProfileData previous, candidate;
} GamesDailyActivation;
static GamesDailyActivation games_daily_activation;

static bool games_daily_target(Persistence *p, GameLibraryRecord *target) {
  const GamesDailyActivation *pending=&games_daily_activation;
  int year=0,month=0,day=0;
  return p && target && pending->active &&
      local_date(&year,&month,&day) && year==pending->year &&
      month==pending->month && day==pending->day &&
      game_library_load(p->profile_directory,pending->target_id,target)==STORE_OK &&
      target->kind==GAME_RECORD_EXACT && target->original_daily &&
      !target->practice && target->result.status==SESSION_ACTIVE &&
      target->revision==pending->target_revision &&
      game_attempt_id_equal(target->id,pending->target_id) &&
      target->exact.session.is_daily &&
      target->exact.session.daily_year==year &&
      target->exact.session.daily_month==month &&
      target->exact.session.daily_day==day;
}

static bool games_daily_activation_offer(Persistence *p, UI *ui, Gfx *gfx) {
  GamesDailyActivation *pending=&games_daily_activation;
  if (!p || !p->enabled || !ui || !gfx || ui->screen!=SCR_TITLE ||
      !pending->active || p->replay_activation_unresolved)
    return false;
  pending->binding=ui_modal_daily_binding(p,ui);
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY,.action=APP_MODAL_DAILY_ACTIVATE_RETRY,
      .binding=pending->binding,.title=T_STORAGE_ERROR,
      .body=p->daily_activation_unresolved ? T_DAILY_BACK_UNCONFIRMED :
          (pending->prepared ? T_GAMES_ACTIVATE_RETRY_PROMPT :
                               T_DAILY_SAVE_RETRY_PROMPT),
      .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
  return ui_modal_open_request(gfx,ui,&request);
}

/* This may run even after date/focus invalidation: undoing only the exact
   candidate is safe; activation itself still requires fresh target consent. */
static bool games_daily_activation_restore(Persistence *p) {
  GamesDailyActivation *pending=&games_daily_activation;
  if (!p || !pending->active || !pending->prepared) return false;
  StoreStatus restored=profile_restore_runtime_activation(
      p->profile_path,&pending->previous,&pending->candidate);
  p->daily_activation_unresolved=restored!=STORE_OK;
  return restored==STORE_OK;
}

static bool games_daily_activation_attempt(Persistence *p, Game *game,
                                            UI *ui, Gfx *gfx, bool retry) {
  GamesDailyActivation *pending=&games_daily_activation;
  if (!p || !p->enabled || !game || !ui || !gfx || !pending->active ||
      p->replay_activation_unresolved || ui->screen!=SCR_TITLE ||
      !app_modal_binding_equal(pending->binding,ui_modal_daily_binding(p,ui)))
    return false;
  /* Never pass an uncertain primary to an unrelated writer, even when
     the old target/date can no longer be activated. */
  if (p->daily_activation_unresolved && !games_daily_activation_restore(p)) {
    (void)games_daily_activation_offer(p,ui,gfx);
    return false;
  }
  GameLibraryRecord target;
  if (!profile_encoded_equal(&pending->previous,&p->profile) ||
      !games_daily_target(p,&target)) {
    pending->active=false;
    (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_READ_ERROR);
    return false;
  }
  if (!pending->prepared) {
    if (retry && (p->capture_failed || p->keep_pending_mask))
      (void)persistence_retry_current(p,game,ui);
    bool ready=games_browser_daily_flush_verified(p) &&
        games_browser_retain_daily_for_rollover(p);
    /* Only this writer's monotonic retention transition may refresh the
       departing slot binding. A different attempt is never adopted. */
    const ProfileSlot *old=&pending->previous.daily;
    const ProfileSlot *current=&p->profile.daily;
    if (old->present!=current->present ||
        (old->present &&
         (!game_attempt_id_equal(old->attempt_id,current->attempt_id) ||
          current->revision<old->revision ||
          (old->retained && !current->retained)))) {
      pending->active=false;
      return false;
    }
    pending->previous=p->profile;
    pending->binding=ui_modal_daily_binding(p,ui);
    if (!ready || p->capture_failed || p->keep_pending_mask ||
        save_policy_dirty(&p->save_policy)) {
      (void)games_daily_activation_offer(p,ui,gfx);
      return false;
    }
    /* Re-read after retention, before freezing the candidate. */
    if (!games_daily_target(p,&target)) {
      pending->active=false;
      (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_READ_ERROR);
      return false;
    }
    pending->candidate=p->profile;
    ProfileSlot *replacement=&pending->candidate.daily;
    memset(replacement,0,sizeof(*replacement));
    replacement->present=true;
    replacement->retained=target.retained;
    replacement->attempt_id=target.id;
    replacement->revision=target.revision;
    replacement->value=target.exact;
    pending->prepared=true;
  }
  ProfileData observed=pending->candidate;
  observed.daily.value=target.exact;
  observed.daily.retained=target.retained;
  if (!profile_encoded_equal(&observed,&pending->candidate)) {
    pending->active=false;
    (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_READ_ERROR);
    return false;
  }
  /* A previous candidate was reconciled before preferences can change. */
  pending->candidate.preferences=p->preferences;
  if (!profile_validate(&pending->candidate)) {
    pending->active=false;
    (void)ui_modal_message(gfx,ui,T_DAILY,T_GAMES_ACTION_FAILED);
    return false;
  }
  ProfileData disk;
  bool known_previous=profile_load_file(p->profile_path,&disk)==STORE_OK &&
      profile_encoded_equal(&disk,&pending->previous);
  if (!known_previous ||
      profile_save_runtime_verified(p->profile_path,p->profile_backup_path,
                                    &pending->candidate)!=STORE_OK) {
    /* Restore before returning to the event pump, including on safe Back
       or lifecycle cancellation. Unknown disk bytes remain untouched. */
    (void)games_daily_activation_restore(p);
    uint64_t failed_at=now_ms();
    save_policy_mark(&p->save_policy,SAVE_DIRTY_DAILY,failed_at);
    save_policy_record_result(&p->save_policy,STORE_IO_ERROR,failed_at);
    if (!games_daily_activation_offer(p,ui,gfx))
      show_toast(ui,tr(ui->language,T_SAVE_FAILED));
    return false;
  }
  p->daily_activation_unresolved=false;
  p->profile=pending->candidate;
  pending->active=false;
  p->game_cache[1].valid=false;
  persistence_refresh_normal(p);
  save_policy_init(&p->save_policy);
  victory_animation_reset();
  restore_saved_session(p,game,ui,true);
  return true;
}

static void games_daily_activation_dispatch(Persistence *p, Game *game,
                                             UI *ui, Gfx *gfx,
                                             const AppModalResult *choice) {
  if (!choice || choice->action!=APP_MODAL_DAILY_ACTIVATE_RETRY ||
      choice->resolution!=APP_MODAL_CHOSEN || choice->button!=1 ||
      !app_modal_binding_equal(choice->binding,games_daily_activation.binding))
    return;
  (void)games_daily_activation_attempt(p,game,ui,gfx,true);
}

/* Canonical record validation precedes both direct resume and activation. */
static bool games_browser_resume_daily(Persistence *p, Game *game, UI *ui,
                                       Gfx *gfx, GameAttemptId id,
                                       uint64_t expected_revision,
                                       int year, int month, int day) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      ui->screen!=SCR_TITLE || persistence_activation_blocked(p)) return false;
  games_daily_activation=(GamesDailyActivation){0};
  games_daily_activation.active=true;
  games_daily_activation.target_id=id;
  games_daily_activation.year=year;
  games_daily_activation.month=month;
  games_daily_activation.day=day;
  GameLibraryRecord target;
  if (game_library_load(p->profile_directory,id,&target)!=STORE_OK) {
    games_daily_activation.active=false;
    (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_READ_ERROR);
    return false;
  }
  games_daily_activation.target_revision=expected_revision;
  if (!games_daily_target(p,&target)) {
    games_daily_activation.active=false;
    (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_READ_ERROR);
    return false;
  }
  const ProfileSlot *old=&p->profile.daily;
  if (old->present && game_attempt_id_equal(old->attempt_id,id) &&
      old->revision>=target.revision) {
    games_daily_activation.active=false;
    victory_animation_reset();
    restore_saved_session(p,game,ui,true);
    return true;
  }
  games_daily_activation.previous=p->profile;
  games_daily_activation.binding=ui_modal_daily_binding(p,ui);
  return games_daily_activation_attempt(p,game,ui,gfx,false);
}

/* Recover one validated earlier library checkpoint on explicit user input.
   This does not publish a hot slot or replace the current board. */
static void games_browser_operation_error(Gfx *gfx, Game *game, UI *ui);

static bool games_browser_recover_selected(Persistence *p, Game *game,
                                           UI *ui, Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      (p->daily_activation_unresolved || p->load_activation_unresolved)) return false;
  AppModalBinding binding;
  if (!games_browser_modal_binding(p, ui, &binding)) return false;
  const GamesRow *row=&games_browser.rows[games_browser.selected];
  if (row->hot_only || !game_library_entry_recoverable(&row->entry))
    return false;
  AppModalRequest request={
      .kind=APP_MODAL_CONFIRM, .action=APP_MODAL_RECOVER_RECORD,
      .binding=binding, .title=T_GAMES, .body=T_GAMES_RECOVER_PROMPT,
      .buttons={T_CANCEL, T_RECOVER}, .button_count=2,
      .destructive_buttons=2u};
  return ui_modal_open_request(gfx,ui,&request);
}

static bool games_browser_recover_confirmed(Persistence *p, Game *game,
                                            UI *ui, Gfx *gfx,
                                            AppModalBinding expected) {
  AppModalBinding actual;
  if (!p || !p->enabled || !game || !ui || !gfx ||
      persistence_activation_blocked(p) ||
      !games_browser_modal_binding(p,ui,&actual) ||
      !app_modal_binding_equal(expected,actual)) return false;
  GamesRow *row=&games_browser.rows[games_browser.selected];
  if (row->hot_only || !game_library_entry_recoverable(&row->entry))
    return false;
  GameLibraryRecord current;
  StoreStatus primary = game_library_load(
      p->profile_directory, row->entry.id, &current);
  /* Stale catalogue metadata cannot justify overriding a healthy,
     incompatible or unreadable primary record. */
  if (primary != STORE_CORRUPT && primary != STORE_NOT_FOUND) {
    ui_modal_message(gfx, ui, T_STORAGE_ERROR, T_GAMES_ACTION_FAILED);
    return false;
  }
  GameLibraryRecord recovered;
  if (game_library_recover_previous(p->profile_directory, row->entry.id,
                                    &recovered) != STORE_OK) {
    ui_modal_message(gfx, ui, T_STORAGE_ERROR, T_GAMES_ACTION_FAILED);
    return false;
  }
  row->entry.kind = recovered.kind;
  row->entry.result = recovered.result;
  row->entry.revision = recovered.revision;
  row->entry.created_utc = recovered.created_utc;
  row->entry.updated_utc = recovered.updated_utc;
  row->entry.finished_utc = recovered.finished_utc;
  row->entry.status = STORE_OK;
  row->entry.previous_status = STORE_OK;
  row->entry.only_backup = false;
  games_browser.detail_open = false;
  games_browser.focus = 0;
  games_browser_preview_selected(p);
  (void)ui_modal_message(gfx, ui, T_GAMES, T_GAMES_RECOVERED);
  return true;
}

static bool games_browser_load_discard_allowed(
    const Persistence *p, bool daily, AppModalBinding target) {
  if (!p || persistence_activation_blocked(p)) return false;
  const ProfileSlot *slot=daily ? &p->profile.daily : &p->profile.normal;
  GameAttemptId target_id={target.key_hi,target.key_lo};
  const ProfileSlot *other=daily?&p->profile.normal:&p->profile.daily;
  if (journey_slot_unsaved_active(other)) return false;
  bool unretained_active=slot->present && !slot->retained &&
      slot->value.session.status==SESSION_ACTIVE &&
      !game_attempt_id_equal(slot->attempt_id,target_id);
  return save_policy_replacement_discard_allowed(
      &p->save_policy,daily,unretained_active,
      p->capture_failed,p->keep_pending_mask);
}

static bool games_browser_load_offer(Persistence *p, UI *ui, Gfx *gfx,
                                      AppModalBinding expected, bool daily,
                                      AppModalAction action) {
  AppModalBinding current;
  if (!p || !p->enabled || !ui || !gfx || persistence_activation_blocked(p) ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(expected,current)) return false;
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY,.action=action,.binding=expected,
      .title=T_UNSAVED_TITLE,.body=T_GAMES_RETRY_SAVE_PROMPT,
      .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
  if (action==APP_MODAL_LOAD_CHECKPOINT) {
    if (games_browser_load_discard_allowed(p,daily,expected)) {
      request.body=T_GAMES_SAFE_DISCARD_PROMPT;
      request.buttons[2]=T_DISCARD;request.button_count=3;
      request.destructive_buttons=4u;
    }
  } else if (action==APP_MODAL_LOAD_KEEP) {
    request.title=T_GAMES_KEEP_TITLE;request.body=T_GAMES_KEEP_PROMPT;
    request.buttons[0]=T_CANCEL;request.buttons[1]=T_LEAVE_SAVE;
    request.buttons[2]=T_LEAVE_ABANDON;request.button_count=3;
    request.destructive_buttons=4u;
  } else if (action!=APP_MODAL_LOAD_RETAIN_RETRY) {
    return false;
  }
  if (!ui_modal_open_request(gfx,ui,&request)) return false;
  const ProfileSlot *slot=daily ? &p->profile.daily : &p->profile.normal;
  games_load_gate=(GamesLoadGate){
      .action=action,.binding=expected,.daily=daily,.target_daily=games_browser.rows[games_browser.selected].entry.result.is_daily,
      .hot_only=games_browser.rows[games_browser.selected].hot_only,
      .departing_id=slot->attempt_id,.departing_revision=slot->revision,
      .departing_present=slot->present,.departing_retained=slot->retained};
  return true;
}

/* Re-read the source before any deferred choice can write another slot. */
static bool games_browser_load_source_valid(const Persistence *p,
                                             const GamesLoadGate *gate) {
  const GamesRow *row=&games_browser.rows[games_browser.selected];
  if (row->hot_only!=gate->hot_only || row->entry.status!=STORE_OK ||
      row->entry.kind!=GAME_RECORD_EXACT ||
      row->entry.result.status!=SESSION_ACTIVE) return false;
  if (row->hot_only) {
    const ProfileSlot *slot=gate->target_daily ? &p->profile.daily : &p->profile.normal;
    return slot->present && slot->revision==gate->binding.revision &&
        slot->attempt_id.high==gate->binding.key_hi &&
        slot->attempt_id.low==gate->binding.key_lo &&
        session_can_continue_runtime(&slot->value.session);
  }
  GameLibraryRecord target;
  return game_library_load(p->profile_directory,row->entry.id,&target)==STORE_OK &&
      target.kind==GAME_RECORD_EXACT &&
      target.revision==gate->binding.revision &&
      target.exact.session.status==SESSION_ACTIVE &&
      target.exact.session.is_daily==gate->target_daily;
}

static bool games_browser_activate_bound(Persistence *p, Game *game, UI *ui,
                                         Gfx *gfx, AppModalBinding expected,
                                         bool preflight_ready,
                                         bool discard_failed_save) {
  if (games_browser.scanning || games_browser.selected >= games_browser.count ||
      !p || !p->enabled)
    return false;
  AppModalBinding actual;
  if (!game || !ui || !gfx ||
      !games_browser_modal_binding(p,ui,&actual) ||
      !app_modal_binding_equal(expected,actual)) return false;
  if (persistence_activation_blocked(p)) {
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
    return false;
  }
  GamesRow row = games_browser.rows[games_browser.selected];
  if (row.entry.status != STORE_OK) {
    if (!row.hot_only && game_library_entry_recoverable(&row.entry))
      return games_browser_recover_selected(p, game, ui, gfx);
    (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
    return false;
  }
  if (row.entry.result.status != SESSION_ACTIVE) {
    /* Never depict a damaged exact board as a healthy finished record.
       Legacy summaries are explicitly metadata-only and remain viewable. */
    if (row.entry.kind == GAME_RECORD_EXACT &&
        !games_browser.preview_valid) {
      (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
      return false;
    }
    games_browser.detail_open = true;
    games_browser.focus = 2;
    return true;
  }

  GameLibraryRecord target;
  bool valid = false;
  bool target_retained = true;
  if (row.hot_only) {
    const ProfileSlot *slots[2] = {&p->profile.normal, &p->profile.daily};
    for (int i = 0; i < 2; ++i) {
      if (slots[i]->present &&
          game_attempt_id_equal(slots[i]->attempt_id, row.entry.id)) {
        /* A hot-only autosave is valid to Resume without becoming retained. */
        target_retained = slots[i]->retained;
        valid = game_library_make_exact(&target, row.entry.id,
                                        slots[i]->revision,
                                        &slots[i]->value, true);
        break;
      }
    }
  } else {
    valid = game_library_load(p->profile_directory, row.entry.id,
                              &target) == STORE_OK;
    if (valid) target_retained = target.retained;
  }
  if (!valid || target.kind != GAME_RECORD_EXACT ||
      target.revision != row.entry.revision ||
      target.exact.session.status != SESSION_ACTIVE) {
    (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
    return false;
  }
  bool daily = target.exact.session.is_daily;
  ProfileSlot *departing = daily ? &p->profile.daily : &p->profile.normal;
  bool same_attempt = departing->present &&
      game_attempt_id_equal(departing->attempt_id, target.id);
  bool prefer_record = !same_attempt;
  if (same_attempt && !row.hot_only) {
    StoreStatus resolution = game_library_resolve_hot_record(
        departing, &target, &prefer_record);
    if (resolution != STORE_OK) {
      games_browser_operation_error(gfx, game, ui);
      return false;
    }
  }
  const ProfileSlot *other=daily?&p->profile.normal:&p->profile.daily;
  bool play_current = ui->prev_screen == SCR_PLAY && ui->session_open &&
                      ui->is_daily == daily &&
                      game_attempt_id_equal(p->active_attempt_id, target.id);
  /* Resuming the board already open is not a replacement. A matching
     destination hot slot, however, may still leave unrelated work in the
     other mode; resolve that working copy before changing the live board. */
  if (same_attempt && !prefer_record &&
      (play_current || !journey_slot_unsaved_active(other))) {
    games_browser_close(p, game, ui);
    if (!play_current) restore_saved_session(p, game, ui, daily);
    return true;
  }
  /* A save gate executes once and yields to the native event owner. */
  if (!preflight_ready) {
    bool saved=persistence_flush(p);
    if (!saved || p->capture_failed || p->keep_pending_mask ||
        save_policy_dirty(&p->save_policy)) {
      (void)games_browser_load_offer(p,ui,gfx,expected,daily,
                                    APP_MODAL_LOAD_CHECKPOINT);
      return false;
    }
    if (journey_slot_unsaved_active(other)) {
      if (journey_slot_needs_keep(other)) {
        (void)games_browser_load_offer(p,ui,gfx,expected,!daily,APP_MODAL_LOAD_KEEP);
        return false;
      }
      if (!journey_interrupt_slot(p,ui,!daily)) {
        (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);
        return false;
      }
    }
    if (games_browser_load_keep_required(departing, same_attempt)) {
      (void)games_browser_load_offer(p,ui,gfx,expected,daily,
                                    APP_MODAL_LOAD_KEEP);
      return false;
    }
  }
  if (!same_attempt && !games_browser_verify_departing(p,daily)) {
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);
    return false;
  }
  /* The other-mode gate can finish without replacing the destination.
     A hot-only target has no archive to load and must resume in place. */
  if (same_attempt && !prefer_record) {
    games_browser_close(p,game,ui);
    restore_saved_session(p,game,ui,daily);
    return true;
  }
  /* A newer record of this same attempt is reconciled without Discard. */
  if (same_attempt) {
    if (game_library_load(p->profile_directory,target.id,&target)!=STORE_OK ||
        target.revision!=expected.revision ||
        game_library_resolve_hot_record(departing,&target,&prefer_record)!=STORE_OK) {
      games_browser_operation_error(gfx,game,ui);
      return false;
    }
    if (!prefer_record) {
      bool play_current=ui->prev_screen==SCR_PLAY && ui->session_open &&
          ui->is_daily==daily &&
          game_attempt_id_equal(p->active_attempt_id,target.id);
      games_browser_close(p,game,ui);
      if (!play_current) restore_saved_session(p,game,ui,daily);
      return true;
    }
  }
  ProfileData candidate = p->profile;
  ProfileSlot *slot = daily ? &candidate.daily : &candidate.normal;
  memset(slot, 0, sizeof(*slot));
  slot->present = true;
  slot->retained = target_retained;
  slot->attempt_id = target.id;
  slot->revision = target.revision;
  slot->value = target.exact;
  candidate.preferences = p->preferences;
  /* The old board remains visible until the new hot pointer is durable. */
  if (!games_browser_commit_profile(
          p, game, ui, gfx, daily, &candidate, discard_failed_save))
    return false;
  p->profile = candidate;
  p->game_cache[daily ? 1 : 0].valid = false;
  persistence_refresh_normal(p);
  save_policy_init(&p->save_policy);
  games_browser.modal_owned = false;
  free(games_browser.rows);
  memset(&games_browser, 0, sizeof(games_browser));
  victory_animation_reset();
  restore_saved_session(p, game, ui, daily);
  return true;
}

static void games_browser_select(Persistence *p, Gfx *gfx, size_t index) {
  if (index >= games_browser.count) return;
  games_browser.selected = index;
  games_browser_preview_selected(p);
  games_browser_ensure_visible(gfx);
}

static void games_browser_operation_error(Gfx *gfx, Game *game,
                                          UI *ui) {
  (void)game;
  (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
}

static bool games_browser_activate(Persistence *p, Game *game, UI *ui,
                                   Gfx *gfx) {
  AppModalBinding binding;
  if (!games_browser_modal_binding(p,ui,&binding)) return false;
  games_load_gate=(GamesLoadGate){0};
  if (p->load_activation_unresolved && games_load_activation.prepared &&
      binding.key_hi==games_load_activation.binding.key_hi &&
      binding.key_lo==games_load_activation.binding.key_lo &&
      binding.revision==games_load_activation.binding.revision) {
    games_load_activation.binding=binding;
    return games_browser_load_activation_offer(p,ui,gfx);
  }
  return games_browser_activate_bound(p,game,ui,gfx,binding,false,false);
}

/* One accepted choice owns exactly one attempt; stale source or departing
   identity cancels before retry, retention or replacement can write. */
static bool games_browser_load_chosen(Persistence *p, Game *game, UI *ui,
                                      Gfx *gfx, const AppModalResult *choice) {
  if (!choice || (choice->action!=APP_MODAL_LOAD_CHECKPOINT &&
      choice->action!=APP_MODAL_LOAD_KEEP &&
      choice->action!=APP_MODAL_LOAD_RETAIN_RETRY)) return false;
  GamesLoadGate gate=games_load_gate;
  games_load_gate=(GamesLoadGate){0};
  AppModalBinding current;
  if (!p || !p->enabled || !game || !ui || !gfx ||
      persistence_activation_blocked(p) ||
      choice->resolution!=APP_MODAL_CHOSEN || choice->action!=gate.action ||
      !app_modal_binding_equal(choice->binding,gate.binding) ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(current,gate.binding)) return false;
  const ProfileSlot *slot=gate.daily ? &p->profile.daily : &p->profile.normal;
  if (slot->present!=gate.departing_present ||
      slot->retained!=gate.departing_retained ||
      slot->revision!=gate.departing_revision ||
      !game_attempt_id_equal(slot->attempt_id,gate.departing_id) ||
      !games_browser_load_source_valid(p,&gate)) return false;
  if (gate.action==APP_MODAL_LOAD_CHECKPOINT) {
    if (choice->button==2) {
      if (!games_browser_load_discard_allowed(p,gate.daily,gate.binding))
        return false;
      return games_browser_activate_bound(p,game,ui,gfx,gate.binding,true,true);
    }
    if (choice->button!=1) return false;
    (void)persistence_retry_current(p,game,ui);
    return games_browser_activate_bound(p,game,ui,gfx,gate.binding,false,false);
  }
  if (gate.action==APP_MODAL_LOAD_KEEP) {
    if (!journey_slot_needs_keep(slot)) return false;
    if (choice->button==2) {
      if (!journey_interrupt_slot(p,ui,gate.daily)) {
        (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);
        return false;
      }
      return games_browser_activate_bound(p,game,ui,gfx,gate.binding,false,false);
    }
    if (choice->button!=1) return false;
    if (games_browser_save_departing(p,gate.daily))
      return games_browser_activate_bound(p,game,ui,gfx,gate.binding,false,false);
  } else {
    if (choice->button!=1) return false;
    if (persistence_retry_current(p,game,ui) &&
        games_browser_save_departing(p,gate.daily))
      return games_browser_activate_bound(p,game,ui,gfx,gate.binding,false,false);
  }
  if (!games_browser_load_offer(p,ui,gfx,gate.binding,gate.daily,
                                 APP_MODAL_LOAD_RETAIN_RETRY))
    show_toast(ui,tr(ui->language,T_SAVE_FAILED));
  return false;
}

/* Reconciliation is independent of source validity; publishing a new
   board still needs the exact selected record and unchanged departing state. */
static void games_browser_load_activation_dispatch(
    Persistence *p, Game *game, UI *ui, Gfx *gfx,
    const AppModalResult *choice) {
  if (!choice || choice->action!=APP_MODAL_LOAD_ACTIVATE_RETRY ||
      choice->resolution!=APP_MODAL_CHOSEN || choice->button!=1 ||
      !games_load_activation.prepared) return;
  AppModalBinding current;
  if (!p || !game || !ui || !gfx ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(choice->binding,current) ||
      !app_modal_binding_equal(current,games_load_activation.binding)) return;
  if (p->load_activation_unresolved && !games_browser_load_restore(p)) {
    (void)games_browser_load_activation_offer(p,ui,gfx);
    return;
  }
  GamesLoadGate source={.binding=current,.daily=games_load_activation.daily,.target_daily=games_load_activation.daily,
      .hot_only=games_browser.rows[games_browser.selected].hot_only};
  if (!profile_encoded_equal(&p->profile,&games_load_activation.previous_live) ||
      !games_browser_load_source_valid(p,&source)) {
    games_load_activation.prepared=false;
    (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
    return;
  }
  GameLibraryRecord record;
  GameAttemptId id={current.key_hi,current.key_lo};
  if (game_library_load(p->profile_directory,id,&record)!=STORE_OK) {
    games_load_activation.prepared=false;
    (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
    return;
  }
  ProfileData observed=games_load_activation.candidate;
  ProfileSlot *selected=games_load_activation.daily ? &observed.daily :
                                                     &observed.normal;
  selected->value=record.exact;selected->retained=record.retained;
  if (!profile_encoded_equal(&observed,&games_load_activation.candidate)) {
    games_load_activation.prepared=false;
    (void)ui_modal_message(gfx,ui,T_GAMES,T_GAMES_UNAVAILABLE);
    return;
  }
  bool discard=games_load_activation.discard_failed_save;
  games_load_activation.prepared=false;
  (void)games_browser_activate_bound(p,game,ui,gfx,current,true,discard);
}

/* The intent is a tiny durable operation marker, not a collection index.
   A failed profile write can be retried after Games closes or Sudokura
   restarts without allocating a second practice attempt. */
static void games_browser_replay_error(Gfx *gfx, UI *ui) {
  if (!ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED))
    show_toast(ui,tr(ui->language,T_GAMES_ACTION_FAILED));
}

static bool games_browser_replay_offer_for_slot(
    Persistence *p, UI *ui, Gfx *gfx, AppModalBinding binding,
    AppModalAction action, bool allow_discard, bool source_daily) {
  AppModalBinding current;
  if (!p || !p->enabled || !ui || !gfx ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(binding,current)) return false;
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY, .action=action, .binding=binding,
      .title=T_STORAGE_ERROR, .body=T_GAMES_RETRY_SAVE_PROMPT,
      .buttons={T_BACK,T_RETRY_SAVE}, .button_count=2};
  switch (action) {
    case APP_MODAL_REPLAY_CHECKPOINT:
      request.title=T_UNSAVED_TITLE;
      if (allow_discard) {
        request.body=T_GAMES_SAFE_DISCARD_PROMPT;
        request.buttons[2]=T_DISCARD;
        request.button_count=3;
        request.destructive_buttons=4u;
      }
      break;
    case APP_MODAL_REPLAY_KEEP:
      request.title=T_GAMES_KEEP_TITLE;
      request.body=T_GAMES_KEEP_PROMPT;
      request.buttons[0]=T_CANCEL;
      request.buttons[1]=T_LEAVE_SAVE;
      request.buttons[2]=T_LEAVE_ABANDON;
      request.button_count=3;
      request.destructive_buttons=4u;
      break;
    case APP_MODAL_REPLAY_RETAIN_RETRY:
      break;
    case APP_MODAL_REPLAY_ACTIVATE_RETRY:
      request.body=T_GAMES_ACTIVATE_RETRY_PROMPT;
      break;
    default:
      return false;
  }
  GameReplayIntent pending_intent={0};
  if (action==APP_MODAL_REPLAY_ACTIVATE_RETRY) {
    if (game_library_replay_intent_load(
            p->profile_directory,&pending_intent)!=STORE_OK ||
        pending_intent.state!=GAME_REPLAY_PREPARED ||
        pending_intent.source_id.high!=binding.key_hi ||
        pending_intent.source_id.low!=binding.key_lo)
      return false;
  }
  if (!ui_modal_open_request(gfx,ui,&request)) return false;
  const ProfileSlot *normal=source_daily?&p->profile.daily:&p->profile.normal;
  games_replay_gate=(GamesReplayGate){
      .action=action, .binding=binding,.daily=source_daily,
      .departing_id=normal->attempt_id,
      .departing_revision=normal->revision,
      .departing_present=normal->present,
      .departing_retained=normal->retained,
      .pending_intent=pending_intent};
  return true;
}

static bool games_browser_replay_offer(
    Persistence *p, UI *ui, Gfx *gfx, AppModalBinding binding,
    AppModalAction action, bool allow_discard) {
  return p && games_browser_replay_offer_for_slot(p,ui,gfx,binding,action,
      allow_discard,journey_auto_daily(p));
}

/* Replay only retains a departing active attempt. Completed or interrupted
   records are already immutable and must not be saved again. */
static bool games_browser_replay_keep_required(const ProfileSlot *slot) {
  return journey_slot_needs_keep(slot);
}

/* Replay-specific save gate: one attempt, then return to the main pump.
   Other Games operations retain their existing checked save protocol. */
static bool games_browser_replay_preflight(
    Persistence *p, Game *game, UI *ui, Gfx *gfx,
    AppModalBinding binding) {
  if (!p || !p->enabled || !game || !ui || !gfx) return false;
  bool flushed=persistence_flush(p);
  if (!flushed || p->capture_failed || p->keep_pending_mask ||
      save_policy_dirty(&p->save_policy)) {
    const ProfileSlot *normal=journey_auto_daily(p)?&p->profile.daily:&p->profile.normal;
    bool unretained_active=normal->present && !normal->retained &&
                            normal->value.session.status==SESSION_ACTIVE;
    bool can_discard=!journey_auto_daily(p) &&
        !journey_slot_unsaved_active(&p->profile.daily) &&
        save_policy_replacement_discard_allowed(
            &p->save_policy,false,unretained_active,
            p->capture_failed,p->keep_pending_mask);
    (void)games_browser_replay_offer(p,ui,gfx,binding,
             APP_MODAL_REPLAY_CHECKPOINT,can_discard);
    return false;
  }
  /* Resolve each unsaved domain before activating the new Normal attempt. */
  for (int i=0;i<2;++i) {
    bool daily=journey_auto_daily(p);
    const ProfileSlot *slot=daily?&p->profile.daily:&p->profile.normal;
    if (!journey_slot_unsaved_active(slot)) {
      if (games_browser_verify_departing(p,false)) return true;
      games_browser_replay_error(gfx,ui);
      return false;
    }
    if (games_browser_replay_keep_required(slot)) {
      (void)games_browser_replay_offer_for_slot(p,ui,gfx,binding,
               APP_MODAL_REPLAY_KEEP,true,daily);
      return false;
    }
    if (!journey_interrupt_slot(p,ui,daily)) {
      games_browser_replay_error(gfx,ui);
      return false;
    }
  }
  if (!games_browser_verify_departing(p,false)) {
    games_browser_replay_error(gfx,ui);
    return false;
  }
  return true;
}

static bool games_browser_pending_dialog(
    Persistence *p, UI *ui, Gfx *gfx, AppModalBinding binding,
    GameReplayIntent intent, TextKey prompt) {
  AppModalBinding current;
  if (!p || !ui || !gfx || intent.state != GAME_REPLAY_PREPARED ||
      !game_attempt_id_valid(intent.source_id) ||
      !game_attempt_id_valid(intent.attempt_id) ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(current,binding)) return false;
  if (prompt != T_GAMES_REPLAY_PENDING_OTHER &&
      prompt != T_GAMES_REPLAY_PENDING_CONFLICT) return false;
  AppModalRequest request = {
      .kind=APP_MODAL_CONFIRM, .action=APP_MODAL_REPLAY_CONFLICT,
      .binding=binding, .title=T_GAMES_REPLAY, .body=prompt,
      .buttons={T_CANCEL,T_DISCARD}, .button_count=2,
      .destructive_buttons=2u};
  if (!ui_modal_open_request(gfx,ui,&request)) return false;
  games_replay_conflict = (GamesReplayConflict){
      .armed=true, .binding=binding, .intent=intent, .prompt=prompt};
  return true;
}

static bool games_browser_replay_confirmed(Persistence *p, Game *game,
                                           UI *ui, Gfx *gfx,
                                           AppModalBinding expected,
                                           bool preflight_ready) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      p->daily_activation_unresolved || p->load_activation_unresolved ||
      games_browser.scanning ||
      games_browser.selected >= games_browser.count)
    return false;
  AppModalBinding current;
  if (!games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(expected,current)) return false;
  const GamesRow row = games_browser.rows[games_browser.selected];
  if (row.hot_only || row.entry.status != STORE_OK ||
      row.entry.kind != GAME_RECORD_EXACT ||
      row.entry.result.status == SESSION_ACTIVE)
    return false;

  GameLibraryRecord source;
  if (game_library_load(p->profile_directory, row.entry.id, &source) !=
          STORE_OK ||
      source.kind != GAME_RECORD_EXACT ||
      source.result.status == SESSION_ACTIVE ||
      source.revision != row.entry.revision) {
    games_browser_replay_error(gfx, ui);
    return false;
  }
  if (!preflight_ready &&
      !games_browser_replay_preflight(p, game, ui, gfx, expected))
    return false;

  GameReplayIntent intent = {0};
  StoreStatus status = game_library_replay_intent_load(
      p->profile_directory, &intent);
  if (status != STORE_OK && status != STORE_NOT_FOUND) {
    games_browser_replay_error(gfx, ui);
    return false;
  }
  bool pending = status == STORE_OK &&
                 intent.state == GAME_REPLAY_PREPARED;

  if (pending) {
    GameLibraryRecord interrupted;
    StoreStatus record_status = game_library_load(
        p->profile_directory, intent.attempt_id, &interrupted);
    bool linked = p->profile.normal.present &&
        p->profile.normal.retained &&
        game_attempt_id_equal(p->profile.normal.attempt_id,
                              intent.attempt_id);
    StoreStatus receipt = record_status == STORE_NOT_FOUND
        ? game_library_receipt_status(p->profile_directory,
                                      intent.attempt_id)
        : STORE_NOT_FOUND;
    if (receipt != STORE_NOT_FOUND && receipt != STORE_OK) {
      games_browser_replay_error(gfx, ui);
      return false;
    }
    if (linked) {
      bool resume_selected = false;
      if (record_status != STORE_OK ||
          game_library_replay_linked_selection(
              &intent, source.id, &p->profile.normal, &interrupted,
              &resume_selected) != STORE_OK) {
        games_browser_replay_error(gfx, ui);
        return false;
      }
      /* A previously committed hot pointer settles the old intent, but
         must never override the user's distinct newly selected source. */
      intent.state = GAME_REPLAY_COMMITTED;
      if (game_library_replay_intent_write(p->profile_directory, &intent) !=
          STORE_OK) {
        games_browser_replay_error(gfx, ui);
        return false;
      }
      if (resume_selected) {
        games_browser.modal_owned = false;
        game_library_scan_close(&games_browser.scanner);
        free(games_browser.rows);
        memset(&games_browser, 0, sizeof(games_browser));
        victory_animation_reset();
        restore_saved_session(p, game, ui, false);
        return true;
      }
      /* Start a fresh Replay of the requested source. The old committed
         practice attempt and its profile record remain discoverable. */
      pending = false;
    } else if (!game_attempt_id_equal(intent.source_id, source.id)) {
      if (record_status != STORE_NOT_FOUND && record_status != STORE_OK) {
        games_browser_replay_error(gfx, ui);
        return false;
      }
      return games_browser_pending_dialog(p,ui,gfx,expected,intent,
                                          T_GAMES_REPLAY_PENDING_OTHER);
    } else if ((record_status == STORE_OK &&
                 !game_library_replay_pending_matches(&source, &interrupted)) ||
               receipt == STORE_OK) {
      return games_browser_pending_dialog(p,ui,gfx,expected,intent,
                                          T_GAMES_REPLAY_PENDING_CONFLICT);
    } else if (record_status != STORE_NOT_FOUND &&
               record_status != STORE_OK) {
      games_browser_replay_error(gfx, ui);
      return false;
    }
  }

  GameLibraryRecord replay;
  GameLibraryHotCache new_cache = {0};
  if (!pending) {
    GameAttemptId fresh;
    if (!persistence_new_attempt_id(p, &fresh)) {
      games_browser_replay_error(gfx, ui);
      return false;
    }
    intent = (GameReplayIntent){source.id, fresh, GAME_REPLAY_PREPARED};
    if (game_library_replay_intent_write(p->profile_directory, &intent) !=
        STORE_OK) {
      games_browser_replay_error(gfx, ui);
      return false;
    }
  }

  status = game_library_load(p->profile_directory, intent.attempt_id, &replay);
  if (status == STORE_NOT_FOUND) {
    /* A crash after intent publication but before record commit reuses the
       reserved attempt ID. No second Replay gets silently created. */
    if (!game_library_prepare_replay(&replay, &source, intent.attempt_id) ||
        game_library_save_runtime(p->profile_directory, &replay, &new_cache) !=
            STORE_OK ||
        game_library_load(p->profile_directory, intent.attempt_id, &replay) !=
            STORE_OK) {
      games_browser_replay_error(gfx, ui);
      return false;
    }
  } else if (status != STORE_OK) {
    games_browser_replay_error(gfx, ui);
    return false;
  }
  if (!game_library_replay_pending_matches(&source, &replay)) {
    games_browser_replay_error(gfx, ui);
    return false;
  }

  ProfileData candidate = p->profile;
  ProfileSlot *normal = &candidate.normal;
  memset(normal, 0, sizeof(*normal));
  normal->present = true;
  normal->retained = true;
  normal->attempt_id = replay.id;
  normal->revision = replay.revision;
  normal->value = replay.exact;
  candidate.preferences = p->preferences;
  if (!profile_validate(&candidate)) {
    games_browser_replay_error(gfx, ui);
    return false;
  }
  if (p->replay_activation_unresolved) {
    /* This retry must first re-establish the previous known-good primary.
       A failed prior write may have installed the original candidate on
       disk, with preferences from the earlier attempt. Match exactly and
       restore without rotating backup before attempting another commit. */
    ProfileData interrupted = candidate;
    interrupted.preferences = p->replay_activation_expected_preferences;
    if (profile_restore_runtime_activation(
            p->profile_path, &p->profile, &interrupted) != STORE_OK) {
      games_browser_replay_error(gfx,ui);
      return false;
    }
    p->replay_activation_unresolved = false;
  }
  if (profile_save_runtime_verified(
          p->profile_path, p->profile_backup_path, &candidate) != STORE_OK) {
    /* A post-rename sync error can leave the candidate on disk although the
       previous live profile is still in memory. Restore only a recognized
       candidate, without rotating the previous valid backup, before the
       main event pump can resume checkpointing. Keep the PREPARED intent. */
    StoreStatus restored = profile_restore_runtime_activation(
        p->profile_path, &p->profile, &candidate);
    p->replay_activation_unresolved = restored != STORE_OK;
    if (p->replay_activation_unresolved) {
      p->replay_activation_expected_preferences = candidate.preferences;
      /* An unknown primary must not be overwritten by an unrelated autosave
         or exit checkpoint until an explicit Replay retry reconciles it. */
      uint64_t failed_at=now_ms();
      save_policy_mark(&p->save_policy,SAVE_DIRTY_NORMAL,failed_at);
      save_policy_record_result(&p->save_policy,STORE_IO_ERROR,failed_at);
    }
    if (!games_browser_replay_offer(p,ui,gfx,expected,
             APP_MODAL_REPLAY_ACTIVATE_RETRY,false))
      show_toast(ui,tr(ui->language,T_SAVE_FAILED));
    return false;
  }

  p->replay_activation_unresolved = false;
  p->profile = candidate;
  p->game_cache[0] = new_cache;
  persistence_refresh_normal(p);
  save_policy_init(&p->save_policy);
  games_browser.modal_owned = false;
  game_library_scan_close(&games_browser.scanner);
  free(games_browser.rows);
  memset(&games_browser, 0, sizeof(games_browser));
  victory_animation_reset();
  restore_saved_session(p, game, ui, false);

  /* Profile activation already succeeded: a marker-cleanup error must
     never strand the live board or pretend the Replay was not saved. */
  intent.state = GAME_REPLAY_COMMITTED;
  if (game_library_replay_intent_write(p->profile_directory, &intent) !=
      STORE_OK) {
    if (!ui_modal_message(gfx,ui,T_STORAGE_ERROR,
                          T_GAMES_REPLAY_FINALIZE_FAILED))
      show_toast(ui,tr(ui->language,T_GAMES_REPLAY_FINALIZE_FAILED));
  }
  return true;
}

static bool games_browser_pending_accepted(
    Persistence *p, Game *game, UI *ui, Gfx *gfx,
    AppModalBinding expected) {
  GamesReplayConflict consent=games_replay_conflict;
  games_replay_conflict=(GamesReplayConflict){0};
  if (!consent.armed ||
      !app_modal_binding_equal(consent.binding,expected))
    return false;
  AppModalBinding current;
  if (!p || !p->enabled || !game || !ui || !gfx ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(current,expected)) return false;
  const GamesRow row=games_browser.rows[games_browser.selected];
  if (row.hot_only || row.entry.status!=STORE_OK ||
      row.entry.kind!=GAME_RECORD_EXACT ||
      row.entry.result.status==SESSION_ACTIVE) return false;
  GameLibraryRecord source;
  StoreStatus source_status=game_library_load(
      p->profile_directory,row.entry.id,&source);
  if (source_status!=STORE_OK) {
    games_browser_replay_error(gfx,ui);
    return false;
  }
  if (source.kind!=GAME_RECORD_EXACT ||
      source.result.status==SESSION_ACTIVE ||
      source.revision!=row.entry.revision)
    return false;
  GameReplayIntent live;
  StoreStatus intent_status=game_library_replay_intent_load(
      p->profile_directory,&live);
  if (intent_status!=STORE_OK) {
    games_browser_replay_error(gfx,ui);
    return false;
  }
  if (live.state!=GAME_REPLAY_PREPARED ||
      !game_attempt_id_equal(live.source_id,consent.intent.source_id) ||
      !game_attempt_id_equal(live.attempt_id,consent.intent.attempt_id))
    return false;
  if (p->profile.normal.present && p->profile.normal.retained &&
      game_attempt_id_equal(p->profile.normal.attempt_id,live.attempt_id))
    return false;
  GameLibraryRecord interrupted;
  StoreStatus record_status=game_library_load(
      p->profile_directory,live.attempt_id,&interrupted);
  if (record_status!=STORE_OK && record_status!=STORE_NOT_FOUND)
    return false;
  StoreStatus receipt=record_status==STORE_NOT_FOUND
      ? game_library_receipt_status(p->profile_directory,live.attempt_id)
      : STORE_NOT_FOUND;
  if (receipt!=STORE_NOT_FOUND && receipt!=STORE_OK)
    return false;
  bool other = !game_attempt_id_equal(live.source_id,source.id);
  bool conflict = !other && ((record_status==STORE_OK &&
      !game_library_replay_pending_matches(&source,&interrupted)) ||
      receipt==STORE_OK);
  bool accepted = other
      ? consent.prompt==T_GAMES_REPLAY_PENDING_OTHER
      : (conflict && consent.prompt==T_GAMES_REPLAY_PENDING_CONFLICT);
  if (!accepted) return false;
  live.state=GAME_REPLAY_ABANDONED;
  if (game_library_replay_intent_write(p->profile_directory,&live)!=STORE_OK) {
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
    return false;
  }
  return games_browser_replay_confirmed(p,game,ui,gfx,expected,false);
}

/* A decision is accepted only for both the same selected source and
   the same departing hot profile state. Every write remains on the owner. */
static bool games_browser_replay_gate_chosen(
    Persistence *p, Game *game, UI *ui, Gfx *gfx,
    AppModalBinding expected, AppModalAction action, unsigned button) {
  GamesReplayGate consent=games_replay_gate;
  games_replay_gate=(GamesReplayGate){0};
  AppModalBinding current;
  if (!p || !p->enabled || !game || !ui || !gfx ||
      action!=consent.action ||
      !app_modal_binding_equal(consent.binding,expected) ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(current,expected)) return false;
  const ProfileSlot *normal=consent.daily?&p->profile.daily:&p->profile.normal;
  if (normal->present!=consent.departing_present ||
      normal->retained!=consent.departing_retained ||
      normal->revision!=consent.departing_revision ||
      !game_attempt_id_equal(normal->attempt_id,consent.departing_id))
    return false;
  switch (action) {
    case APP_MODAL_REPLAY_CHECKPOINT:
      if (button==2) {
        bool unretained_active=normal->present && !normal->retained &&
            normal->value.session.status==SESSION_ACTIVE;
        if (consent.daily || journey_slot_unsaved_active(&p->profile.daily) ||
            !save_policy_replacement_discard_allowed(
                &p->save_policy,false,unretained_active,
                p->capture_failed,p->keep_pending_mask)) return false;
        return games_browser_replay_confirmed(p,game,ui,gfx,expected,true);
      }
      if (button!=1) return false;
      (void)persistence_retry_current(p,game,ui);
      return games_browser_replay_confirmed(p,game,ui,gfx,expected,false);
    case APP_MODAL_REPLAY_KEEP:
    case APP_MODAL_REPLAY_RETAIN_RETRY: {
      GameLibraryRecord source;
      GameAttemptId id={expected.key_hi,expected.key_lo};
      if (game_library_load(p->profile_directory,id,&source)!=STORE_OK ||
          source.revision!=expected.revision || source.kind!=GAME_RECORD_EXACT ||
          source.result.status==SESSION_ACTIVE) return false;
      if (action==APP_MODAL_REPLAY_KEEP) {
        if (!games_browser_replay_keep_required(normal)) return false;
        if (button==2) {
          if (!journey_interrupt_slot(p,ui,consent.daily)) {
            games_browser_replay_error(gfx,ui);
            return false;
          }
          return games_browser_replay_confirmed(p,game,ui,gfx,expected,false);
        }
      }
      if (button!=1) return false;
      if ((action!=APP_MODAL_REPLAY_RETAIN_RETRY ||
           persistence_retry_current(p,game,ui)) &&
          games_browser_save_departing(p,consent.daily))
        return games_browser_replay_confirmed(p,game,ui,gfx,expected,false);
      if (!games_browser_replay_offer_for_slot(p,ui,gfx,expected,
              APP_MODAL_REPLAY_RETAIN_RETRY,false,consent.daily))
        show_toast(ui,tr(ui->language,T_SAVE_FAILED));
      return false;
    }
    case APP_MODAL_REPLAY_ACTIVATE_RETRY: {
      if (button!=1 || consent.pending_intent.state!=GAME_REPLAY_PREPARED)
        return false;
      GameReplayIntent live={0};
      if (game_library_replay_intent_load(
              p->profile_directory,&live)!=STORE_OK ||
          live.state!=GAME_REPLAY_PREPARED ||
          !game_attempt_id_equal(live.source_id,
                                 consent.pending_intent.source_id) ||
          !game_attempt_id_equal(live.attempt_id,
                                 consent.pending_intent.attempt_id))
        return false;
      return games_browser_replay_confirmed(p,game,ui,gfx,expected,true);
    }
    default:
      return false;
  }
}

/* Replay starts with record-bound consent; save, retention and activation
   retries return through the SDL owner with their original identity. */
static bool games_browser_replay_selected(Persistence *p, Game *game,
                                          UI *ui, Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      (p->daily_activation_unresolved || p->load_activation_unresolved)) return false;
  AppModalBinding binding;
  if (!games_browser_modal_binding(p,ui,&binding)) return false;
  const GamesRow *row=&games_browser.rows[games_browser.selected];
  if (row->hot_only || row->entry.status != STORE_OK ||
      row->entry.kind != GAME_RECORD_EXACT ||
      row->entry.result.status == SESSION_ACTIVE) return false;
  /* Back or lifecycle cancellation can close the prior retry modal while
     the disk profile remains uncertain. Only the same PREPARED attempt may
     be retried; never start a different Replay through this guard. */
  if (p->replay_activation_unresolved) {
    bool offered=games_browser_replay_offer(p,ui,gfx,binding,
                                            APP_MODAL_REPLAY_ACTIVATE_RETRY,
                                            false);
    if (!offered) games_browser_replay_error(gfx,ui);
    return offered;
  }
  AppModalRequest request={
      .kind=APP_MODAL_CONFIRM, .action=APP_MODAL_REPLAY,
      .binding=binding, .title=T_GAMES_REPLAY,
      .body=T_GAMES_REPLAY_START_PROMPT,
      .buttons={T_CANCEL,T_GAMES_REPLAY}, .button_count=2};
  return ui_modal_open_request(gfx,ui,&request);
}

/* Delete is resolved by the SDL owner only after a matching choice. */
static bool games_browser_delete_confirmed(Persistence *p,Game *game,
                                           UI *ui,Gfx *gfx,
                                           AppModalBinding expected) {
  AppModalBinding current;
  if (!p || !p->enabled || !game || !ui || !gfx ||
      persistence_activation_blocked(p) ||
      !games_browser_modal_binding(p,ui,&current) ||
      !app_modal_binding_equal(expected,current)) return false;
  GameAttemptId id=games_browser.rows[games_browser.selected].entry.id;
  if(!persistence_flush(p)){
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
    return false;
  }
  ProfileData candidate;
  if(!game_library_forget_attempt(&candidate,&p->profile,id)){
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
    return false;
  }
  bool deleting_live=ui->session_open &&
      game_attempt_id_equal(p->active_attempt_id,id);
  bool removed_normal=p->profile.normal.present &&
      game_attempt_id_equal(p->profile.normal.attempt_id,id);
  bool removed_daily=p->profile.daily.present &&
      game_attempt_id_equal(p->profile.daily.attempt_id,id);
  bool receipt_committed=false;
  StoreStatus cleanup=game_library_delete_with_receipt(
      p->profile_directory,id,&receipt_committed);
  StoreStatus receipt=game_library_receipt_status(p->profile_directory,id);
  if(!receipt_committed || receipt!=STORE_OK){
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_ACTION_FAILED);
    return false;
  }
  /* Receipt is durable even if unlink/profile update fails. Never stage
     this attempt again, and never let an older profile resurrect it. */
  if(deleting_live){
    ui->session_open=false;
    p->active_attempt_id=(GameAttemptId){0,0};
    persistence_set_replay_origin(p,NULL);
  }
  p->profile=candidate;
  if(removed_normal)p->game_cache[0].valid=false;
  if(removed_daily)p->game_cache[1].valid=false;
  persistence_refresh_normal(p);
  refresh_resume_info(p,ui);
  p->profile.preferences=p->preferences;
  bool profile_written=profile_save_runtime_file(
      p->profile_path,p->profile_backup_path,&p->profile)==STORE_OK;
  if(profile_written)save_policy_init(&p->save_policy);
  else{
    uint64_t now=now_ms();
    save_policy_mark(&p->save_policy,SAVE_DIRTY_RESULTS|
                     SAVE_DIRTY_NORMAL|SAVE_DIRTY_DAILY,now);
    save_policy_record_result(&p->save_policy,STORE_IO_ERROR,now);
  }
  if(deleting_live){
    games_browser.modal_owned=false;
    games_browser_close(p,game,ui);
    go_home_base(p,game,ui,false);
  }else{
    size_t index=games_browser.selected;
    if(index+1u<games_browser.count)
      memmove(&games_browser.rows[index],&games_browser.rows[index+1],
              (games_browser.count-index-1u)*sizeof(GamesRow));
    --games_browser.count;
    if(games_browser.selected>=games_browser.count)
      games_browser.selected=games_browser.count?games_browser.count-1u:0;
    games_browser.detail_open=false;
    games_browser.focus=games_browser.count?0:2;
    games_browser_preview_selected(p);
    games_browser_ensure_visible(gfx);
  }
  if(cleanup!=STORE_OK || !profile_written)
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_GAMES_DELETE_PENDING);
  return true;
}

static bool games_browser_delete_selected(Persistence *p,Game *game,
                                          UI *ui,Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx ||
      (p->daily_activation_unresolved || p->load_activation_unresolved)) return false;
  AppModalBinding binding;
  if (!games_browser_modal_binding(p,ui,&binding)) return false;
  AppModalRequest request = {
      .kind=APP_MODAL_CONFIRM, .action=APP_MODAL_DELETE,
      .binding=binding, .title=T_GAMES_DELETE,
      .body=T_GAMES_DELETE_PROMPT,
      .buttons={T_CANCEL,T_GAMES_DELETE}, .button_count=2,
      .destructive_buttons=2u
  };
  return ui_modal_open_request(gfx,ui,&request);
}

/* Painted bounds only; semantics never reconstruct a second preview layout. */
static struct {
  SDL_Rect rect;
  GameAttemptId id;
  uint64_t revision;
  int width,height;
  bool valid,detail;
} games_browser_semantic_board;

/* Record previews show only visible saved digits and notes, never the
   hidden solution. The entered digits use the established accent color. */
static void games_browser_draw_saved_board(Gfx *gfx, Theme theme,
                                            const Game *board, SDL_Rect area) {
  if (!gfx || !board || area.w < 72 || area.h < 72) return;
  int side = area.w < area.h ? area.w : area.h;
  int cell = side/9;
  if (cell < 8) return;
  side = cell*9;
  int x = area.x + (area.w-side)/2;
  int y = area.y + (area.h-side)/2;
  if (games_browser.selected<games_browser.count) {
    const GameLibraryEntry *entry=&games_browser.rows[games_browser.selected].entry;
    games_browser_semantic_board.rect=(SDL_Rect){x,y,side,side};
    games_browser_semantic_board.id=entry->id;
    games_browser_semantic_board.revision=entry->revision;
    games_browser_semantic_board.width=gfx->width;
    games_browser_semantic_board.height=gfx->height;
    games_browser_semantic_board.detail=games_browser.detail_open;
    games_browser_semantic_board.valid=true;
  }
  draw_round_rect(gfx->ren,(SDL_Rect){x-3,y-3,side+6,side+6},5,theme.btn);
  for (int index = 0; index < 81; ++index) {
    int col = index%9, row = index/9;
    SDL_Rect square = {x+col*cell+1,y+row*cell+1,cell-2,cell-2};
    if (board->puzzle[index]) {
      char number[2] = {(char)('0'+board->puzzle[index]),0};
      SDL_Color ink = board->fixed[index] ? theme.btnfg : theme.title;
      (void)draw_fitted_text(gfx,number,ink,square,
                             cell > 33 ? 24 : cell-5,10);
    } else if (board->notes[index] && cell >= 18) {
      for (int digit = 1; digit <= 9; ++digit) {
        /* Notes use bit positions 1..9, not 0..8. */
        if (!(board->notes[index] & (1u<<digit))) continue;
        int nx = square.x+(digit-1)%3*(cell/3);
        int ny = square.y+(digit-1)/3*(cell/3);
        if (cell >= 30) {
          char note[2] = {(char)('0'+digit),0};
          int width=0,height=0;
          SDL_Texture *texture = render_text(
              gfx,cached_font(gfx,12),note,theme.dim,&width,&height);
          int available=cell/3-2;
          if (!texture || width<=0 || height<=0 || available<=0) continue;
          /* draw_fitted_text reserves 8px horizontally and 4px vertically,
             which rejects most pencil glyphs in a 3x3 mini-cell. Scale
             the cached glyph directly, preserving its proportions. */
          if (width>available) {
            height=(height*available+width/2)/width;
            width=available;
          }
          if (height>available) {
            width=(width*available+height/2)/height;
            height=available;
          }
          if (width<1 || height<1) continue;
          SDL_Rect dst={nx+(cell/3-width)/2,ny+(cell/3-height)/2,
                        width,height};
          (void)SDL_RenderCopy(gfx->ren,texture,NULL,&dst);
        } else {
          draw_rect(gfx->ren,nx+cell/6,ny+cell/6,2,2,theme.dim);
        }
      }
    }
  }
  for (int index = 0; index <= 9; ++index) {
    SDL_Color border = index%3==0 ? theme.btnfg : theme.dim;
    int grid_x = x+index*cell, grid_y = y+index*cell;
    draw_line(gfx->ren,grid_x,y,grid_x,y+side,border);
    draw_line(gfx->ren,x,grid_y,x+side,grid_y,border);
    if (index%3==0 && index<9) {
      draw_line(gfx->ren,grid_x+1,y,grid_x+1,y+side,border);
      draw_line(gfx->ren,x,grid_y+1,x+side,grid_y+1,border);
    }
  }
}

static void games_browser_progress(const Game *board,int *filled,int *total) {
  *filled=0;
  *total=0;
  if (!board) return;
  for (int i=0;i<81;++i) {
    if (!board->fixed[i]) {
      ++*total;
      if (board->puzzle[i]) ++*filled;
    }
  }
}

static void games_browser_draw_button(Gfx *gfx, Theme theme, SDL_Rect rect,
                                      const char *text, bool focused,
                                      bool enabled, SDL_Color color,
                                      UiGlyph glyph, bool primary) {
  int mx=0,my=0;
  Uint32 mouse=SDL_GetMouseState(&mx,&my);
  bool hovered=enabled&&point_in(rect,mx,my);
  bool pressed=hovered&&(mouse & SDL_BUTTON(SDL_BUTTON_LEFT));
  SDL_Color background=!enabled ? theme.palette_bg :
                       primary ? theme.title :
                       hovered ? theme.hover : theme.btn;
  SDL_Color foreground=!enabled ? theme.dim :
                       primary ? theme.bg : color;
  SDL_Rect face=polish_button_face(gfx,theme,rect,background,
                                    pressed,!enabled);
  if (gfx->mobile_layout) {
    SDL_Rect label=face;label.x+=6;label.w-=12;
    (void)polish_draw_wrapped_fit(gfx,text,foreground,label,17,13,true);
  } else
    ui_draw_icon_label(gfx,face,text,glyph,foreground,17);
  if (focused&&enabled&&(!gfx->mobile_layout||ui_keyboard_focus_visible))draw_focus_ring(gfx->ren,rect,theme.sel_outline);
}

static void games_browser_result_description(const GamesRow *row, Language language,
                                                char *text, size_t capacity) {
  const ProfileResult *r=&row->entry.result;
  unsigned long long seconds=r->elapsed_ms/1000u;
  int n=snprintf(text,capacity,"%s · %s · %s\n%02llu:%02llu · %s: %u · %s: %u\n%s%s%s",
      tr(language,r->status==SESSION_WON?T_YOU_WIN:r->status==SESSION_INTERRUPTED?T_JOURNEY_INTERRUPTED:T_JOURNEY_RETRY),
      tr(language,mode_key(r->mode)),difficulty_name(language,r->difficulty),
      seconds/60u,seconds%60u,tr(language,T_ERRORS),r->mistakes,
      tr(language,T_GAMES_STRIKES),r->strikes,
      r->practice?tr(language,T_GAMES_PRACTICE):tr(language,T_GAMES_FINISHED),
      r->assisted?" · ":"",r->assisted?tr(language,T_ASSISTED):"");
  if(n<0 || (size_t)n>=capacity)return;
  size_t used=(size_t)n;
  if(row->attempts) {
    if(used+1<capacity)text[used++]='\n';
    n=snprintf(text+used,capacity-used,tr(language,T_JOURNEY_ATTEMPTS_FMT),row->attempts,row->setbacks);
    if(n<0 || (size_t)n>=capacity-used)return;
    used+=(size_t)n;
  }
  if(row->entry.finished_utc && used+25<capacity) {
    time_t finished=(time_t)row->entry.finished_utc;struct tm *date=gmtime(&finished);
    if(date) { text[used++]='\n';strftime(text+used,capacity-used,"%Y-%m-%d UTC",date); }
  }
}

static void games_browser_render(Gfx *gfx, const Game *game, UI *ui) {
  (void)game;
  games_browser_semantic_board.valid=false;
  Theme theme=ui->dark_theme?theme_dark():theme_light();
  GamesBrowserLayout lay=games_browser_layout(gfx);
  SDL_Rect heading=lay.title;
  ui_draw_glyph(gfx->ren,
                (SDL_Rect){heading.x+4,heading.y+8,24,24},
                games_browser.view==GAMES_SAVED?UI_GLYPH_FOLDER:UI_GLYPH_TROPHY,theme.title);
  heading.x+=31;
  heading.w-=31;
  (void)draw_fitted_text(gfx,tr(ui->language,games_browser.view==GAMES_SAVED?T_GAMES_LIBRARY_TITLE:T_JOURNEY),
                         theme.btnfg,heading,30,15);
  const TextKey tabs[3]={T_GAMES,T_JOURNEY_WON,T_JOURNEY_RETRY};
  for (int i=0;i<3;++i) {
    SDL_Color color=i==1?(ui->dark_theme?(SDL_Color){103,211,153,255}:(SDL_Color){16,101,57,255}):i==2?(ui->dark_theme?(SDL_Color){130,186,255,255}:(SDL_Color){34,82,146,255}):theme.title;
    bool selected_tab=games_browser.view==(GamesView)i;
    draw_round_rect(gfx->ren,lay.tabs[i],7,selected_tab?theme.btn:theme.palette_bg);
    SDL_Rect label=lay.tabs[i];label.x+=4;label.w-=8;
    (void)polish_draw_wrapped_fit(gfx,tr(ui->language,tabs[i]),color,label,16,10,true);
    if(selected_tab) {
      SDL_Rect marker={lay.tabs[i].x+12,lay.tabs[i].y+lay.tabs[i].h-4,lay.tabs[i].w-24,3};
      draw_round_rect(gfx->ren,marker,1,color);
    }
    if(games_browser.focus==7+i&&(!gfx->mobile_layout||ui_keyboard_focus_visible))draw_focus_ring(gfx->ren,lay.tabs[i],color);
  }

  if (games_browser.detail_open) {
    const GamesRow *row=&games_browser.rows[games_browser.selected];
    SDL_Rect surface={lay.title.x,lay.list.y,lay.title.w,
                       lay.back.y-lay.list.y-12};
    draw_round_rect(gfx->ren,surface,11,theme.palette_bg);
    /* Short landscape windows need a side-by-side finished preview:
       a tiny 9px Sudoku cell hides its number entirely. */
    bool compact_landscape=surface.w>=520 && surface.h<300;
    int free_height=surface.h-170;
    int side=surface.w-40;
    if (compact_landscape) {
      side=surface.h-34;
      if (side>210)side=210;
    } else if (side>free_height) side=free_height;
    int detail_max_side=gfx->width>=2200?560:
                         gfx->width>=1500?480:420;
    if (side>detail_max_side)side=detail_max_side;
    if (side<80)side=80;
    SDL_Rect board=compact_landscape
        ? (SDL_Rect){surface.x+18,
                     surface.y+(surface.h-side)/2,side,side}
        : (SDL_Rect){surface.x+(surface.w-side)/2,
                     surface.y+12,side,side};
    if(games_browser.preview_valid)
      games_browser_draw_saved_board(
          gfx,theme,&games_browser.preview.game,board);
    else
      (void)polish_draw_wrapped_fit(
          gfx,tr(ui->language,T_GAMES_SUMMARY_ONLY),theme.dim,board,17,10,true);
    char description[640];
    games_browser_result_description(row,ui->language,description,sizeof(description));
    SDL_Rect info=compact_landscape
        ? (SDL_Rect){board.x+side+18,surface.y+12,surface.x+surface.w-board.x-side-34,surface.h-24}
        : (SDL_Rect){surface.x+16,board.y+side+12,surface.w-32,surface.y+surface.h-board.y-side-22};
    (void)polish_draw_wrapped_fit(gfx,description,theme.btnfg,info,17,10,true);
    bool can_replay=!row->hot_only&&row->entry.kind==GAME_RECORD_EXACT&&
                    row->entry.status==STORE_OK;
    games_browser_draw_button(gfx,theme,lay.back,tr(ui->language,T_BACK),
        games_browser.focus==2,true,theme.btnfg,UI_GLYPH_BACK,false);
    games_browser_draw_button(gfx,theme,lay.replay,
        tr(ui->language,T_JOURNEY_RETRY_ACTION),games_browser.focus==3,can_replay,
        theme.btnfg,UI_GLYPH_REPLAY,false);
    games_browser_draw_button(gfx,theme,lay.remove,
        tr(ui->language,games_browser.view==GAMES_SAVED?T_GAMES_DELETE:T_JOURNEY_ATTEMPTS),games_browser.focus==4,games_browser.view!=JOURNEY_ATTEMPTS,
        theme.btnfg,games_browser.view==GAMES_SAVED?UI_GLYPH_TRASH:UI_GLYPH_EYE,false);
    return;
  }

  if(!games_browser.count && !games_browser.scanning) {
    SDL_Rect empty={lay.list.x,lay.list.y,lay.title.w,lay.detail.y+lay.detail.h-lay.list.y};
    int card_h=empty.h<220?empty.h:220;
    empty.y+=(empty.h-card_h)/2;empty.h=card_h;
    draw_round_rect(gfx->ren,empty,16,theme.palette_bg);
    SDL_Color accent=games_browser.view==JOURNEY_WON
        ?(ui->dark_theme?(SDL_Color){245,202,107,255}:(SDL_Color){142,91,13,255}):theme.title;
    SDL_Rect badge={empty.x+(empty.w-48)/2,empty.y+22,48,48};
    ui_draw_glyph(gfx->ren,badge,games_browser.view==GAMES_SAVED?UI_GLYPH_FOLDER:
        games_browser.view==JOURNEY_RETRY?UI_GLYPH_REPLAY:UI_GLYPH_TROPHY,accent);
    SDL_Rect message={empty.x+20,badge.y+badge.h+16,empty.w-40,empty.y+empty.h-badge.y-badge.h-28};
    (void)polish_draw_wrapped_fit(gfx,tr(ui->language,
        games_browser.view==GAMES_SAVED?T_GAMES_EMPTY:
        games_browser.view==JOURNEY_RETRY?T_JOURNEY_RETRY_EMPTY:T_JOURNEY_WON_EMPTY),
        theme.dim,message,18,13,true);
    games_browser_draw_button(gfx,theme,lay.back,tr(ui->language,T_BACK),
        games_browser.focus==2,true,theme.btnfg,UI_GLYPH_BACK,false);
    return;
  }
  draw_round_rect(gfx->ren,lay.detail,12,theme.palette_bg);

  size_t last=games_browser.scroll+(size_t)lay.visible;
  if(last>games_browser.count)last=games_browser.count;
  for(size_t index=games_browser.scroll;index<last;++index) {
    const GamesRow *row=&games_browser.rows[index];
    const GameLibraryEntry *entry=&row->entry;
    SDL_Rect hit = games_browser_row_rect(lay, (int)(index-games_browser.scroll));
    SDL_Rect rect={hit.x+7,hit.y+5,hit.w-14,hit.h-7};
    bool selected=index==games_browser.selected;
    bool pressed=ui_pointer_pressed(hit);
    draw_round_rect(gfx->ren,rect,8,
                    pressed?theme.sel:selected?theme.hover:theme.btn);
    if(selected)
      draw_round_rect(gfx->ren,(SDL_Rect){rect.x,rect.y,4,rect.h},
                      2,theme.title);
    SDL_Rect glyph={rect.x+9,rect.y+(rect.h-21)/2,21,21};
    ui_draw_glyph(gfx->ren,glyph,
        entry->result.status==SESSION_ACTIVE?UI_GLYPH_PLAY:UI_GLYPH_EYE,
        selected?theme.title:theme.dim);
    char caption[180];
    const char *status=game_library_entry_recoverable(entry)
        ?tr(ui->language,T_GAMES_RECOVER_LABEL)
        :entry->status!=STORE_OK?tr(ui->language,T_GAMES_UNAVAILABLE)
        :entry->result.practice?tr(ui->language,T_GAMES_PRACTICE)
        :entry->result.status==SESSION_ACTIVE
            ?(row->hot_only?tr(ui->language,T_GAMES_AUTOSAVE)
                            :tr(ui->language,T_GAMES_IN_PROGRESS))
            :tr(ui->language,entry->result.status==SESSION_WON
                                  ?T_YOU_WIN:entry->result.status==SESSION_INTERRUPTED?T_JOURNEY_INTERRUPTED:T_JOURNEY_RETRY);
    if(entry->status==STORE_OK)
      (void)snprintf(caption,sizeof(caption),"%s · %s",
           tr(ui->language,mode_key(entry->result.mode)),
           difficulty_name(ui->language,entry->result.difficulty));
    else
      (void)snprintf(caption,sizeof(caption),"%s",
                     tr(ui->language,T_GAMES_UNAVAILABLE));
    int label_x=rect.x+38;
    SDL_Rect main_label={label_x,rect.y+2,rect.w-48,26};
    SDL_Rect sub_label={label_x,rect.y+rect.h-25,rect.w-48,21};
    if(entry->status!=STORE_OK) {
      SDL_Rect warning={label_x,rect.y+6,rect.w-48,rect.h-12};
      (void)polish_draw_wrapped_fit(gfx,caption,theme.dim,warning,14,12,true);
    } else {
      (void)draw_fitted_text(gfx,caption,theme.btnfg,main_label,17,10);
      (void)draw_fitted_text(gfx,status,theme.dim,sub_label,13,10);
    }
    if(selected&&games_browser.focus==0&&(!gfx->mobile_layout||ui_keyboard_focus_visible))
      draw_focus_ring(gfx->ren,rect,theme.sel_outline);
  }
  if(!games_browser.count) {
    SDL_Rect empty={lay.list.x+18,lay.list.y+24,lay.list.w-36,
                    lay.list.h-48};
    (void)polish_draw_wrapped_fit(gfx,
        tr(ui->language,games_browser.scanning
            ?T_GAMES_LOADING:games_browser.view==GAMES_SAVED?T_GAMES_EMPTY:games_browser.view==JOURNEY_RETRY?T_JOURNEY_RETRY_EMPTY:T_JOURNEY_WON_EMPTY),theme.dim,empty,17,10,true);
  }

  /* Current list range remains visible for pointer-only and keyboard users. */
  size_t last_visible = games_browser.scroll + (size_t)lay.visible;
  if (last_visible > games_browser.count) last_visible = games_browser.count;
  char page_range[100];
  (void)snprintf(page_range,sizeof(page_range),
                 tr(ui->language,T_GAMES_PAGE_RANGE_FMT),
                 games_browser.count ? games_browser.scroll + 1u : 0u,
                 last_visible,games_browser.count);
  (void)draw_fitted_text(gfx,page_range,theme.dim,lay.page_label,13,10);
  games_browser_draw_button(gfx,theme,lay.page_previous,
      tr(ui->language,T_GAMES_PREVIOUS_PAGE),games_browser.focus==5,
      games_browser_page_enabled(gfx,-1),theme.btnfg,UI_GLYPH_BACK,false);
  games_browser_draw_button(gfx,theme,lay.page_next,
      tr(ui->language,T_GAMES_NEXT_PAGE),games_browser.focus==6,
      games_browser_page_enabled(gfx,1),theme.btnfg,UI_GLYPH_PLAY,false);

  SDL_Rect detail_header={lay.detail.x+12,lay.detail.y+8,
                          lay.detail.w-24,27};
  (void)draw_fitted_text(gfx,tr(ui->language,games_browser.view==GAMES_SAVED?T_GAMES_PREVIEW:
      games_browser.view==JOURNEY_WON?T_JOURNEY_WON:games_browser.view==JOURNEY_RETRY?T_JOURNEY_RETRY:T_JOURNEY_ATTEMPTS),
                         theme.btnfg,detail_header,17,11);
  if(games_browser.selected<games_browser.count) {
    const GamesRow *row=&games_browser.rows[games_browser.selected];
    const ProfileResult *result=&row->entry.result;
    const Game *board=games_browser.preview_valid
        ?&games_browser.preview.game:NULL;
    bool spacious=lay.side_by_side && lay.detail.h>=320;
    SDL_Rect preview;
    SDL_Rect summary;
    if(spacious) {
      int side=lay.detail.w-48;
      int height_limit=lay.detail.h-167;
      if(side>height_limit)side=height_limit;
      int preview_max_side=gfx->width>=2500?600:
                           gfx->width>=1500?520:380;
      if(side>preview_max_side)side=preview_max_side;
      if(side<81)side=81;
      preview=(SDL_Rect){lay.detail.x+(lay.detail.w-side)/2,
                         lay.detail.y+44,side,side};
      summary=(SDL_Rect){lay.detail.x+18,preview.y+side+16,
                          lay.detail.w-36,lay.detail.h-side-68};
    } else if(lay.detail.h>=125 && lay.detail.w>=300) {
      int side=lay.detail.h-53;
      if(side>118)side=118;
      preview=(SDL_Rect){lay.detail.x+12,lay.detail.y+38,side,side};
      summary=(SDL_Rect){lay.detail.x+side+22,lay.detail.y+37,
                          lay.detail.w-side-34,lay.detail.h-42};
    } else {
      preview=(SDL_Rect){0,0,0,0};
      summary=(SDL_Rect){lay.detail.x+15,lay.detail.y+37,
                          lay.detail.w-30,lay.detail.h-43};
    }
    /* Keep the incomplete-scan warning out of progress/summary copy. */
    if (games_browser.incomplete && summary.h>=53) summary.h-=24;
    if(board && preview.w>=72)
      games_browser_draw_saved_board(gfx,theme,board,preview);
    else if(!board && preview.w>=72)
      (void)polish_draw_wrapped_fit(
          gfx,tr(ui->language,T_GAMES_SUMMARY_ONLY),theme.dim,
          preview,13,10,true);

    char summary_line[220];
    unsigned long long sec=(unsigned long long)(result->elapsed_ms/1000u);
    (void)snprintf(summary_line,sizeof(summary_line),"%s · %s · %02llu:%02llu",
         tr(ui->language,mode_key(result->mode)),
         difficulty_name(ui->language,result->difficulty),
         sec/60u,sec%60u);
    SDL_Rect text_rect={summary.x,summary.y,summary.w,26};
    (void)draw_fitted_text(gfx,summary_line,theme.btnfg,
                           text_rect,16,10);
    if(board) {
      int filled=0,total=0;
      games_browser_progress(board,&filled,&total);
      char progress[160];
      (void)snprintf(progress,sizeof(progress),
                     tr(ui->language,T_GAMES_FILLED_FMT),filled,total);
      text_rect.y+=28;text_rect.h=25;
      (void)draw_fitted_text(gfx,progress,theme.dim,text_rect,14,10);
      int bar_y=text_rect.y+text_rect.h+5;
      if(bar_y+8<summary.y+summary.h && summary.w>36) {
        SDL_Rect track={summary.x+7,bar_y,summary.w-14,6};
        draw_round_rect(gfx->ren,track,3,theme.btn);
        if(total>0&&filled>0) {
          SDL_Rect bar=track;
          bar.w=track.w*filled/total;
          if(bar.w<3)bar.w=3;
          draw_round_rect(gfx->ren,bar,3,theme.title);
        }
      }
    } else {
      text_rect.y+=28;
      text_rect.h=summary.h>39?24:summary.h-27;
      if(text_rect.h>10)
        (void)polish_draw_wrapped_fit(gfx,
            tr(ui->language,game_library_entry_recoverable(&row->entry)
                ?T_GAMES_RECOVER_HINT:T_GAMES_SUMMARY_ONLY),
            theme.dim,text_rect,13,10,true);
    }
    if(games_browser.incomplete) {
      SDL_Rect warning={lay.detail.x+12,lay.detail.y+lay.detail.h-25,
                        lay.detail.w-24,19};
      (void)draw_fitted_text(gfx,
          tr(ui->language,T_GAMES_SCAN_INCOMPLETE),
          theme.text_wrong,warning,12,10);
    }
  } else if(!games_browser.scanning) {
    SDL_Rect message={lay.detail.x+12,lay.detail.y+37,
                      lay.detail.w-24,lay.detail.h-51};
    (void)polish_draw_wrapped_fit(gfx,
        tr(ui->language,games_browser.view==GAMES_SAVED?T_GAMES_EMPTY:games_browser.view==JOURNEY_RETRY?T_JOURNEY_RETRY_EMPTY:T_JOURNEY_WON_EMPTY),theme.dim,message,16,10,true);
  }

  bool selected=games_browser.selected<games_browser.count;
  bool active=!games_browser.scanning && selected &&
      games_browser.rows[games_browser.selected].entry.status==STORE_OK &&
      games_browser.rows[games_browser.selected].entry.result.status==
          SESSION_ACTIVE;
  bool can_open=!games_browser.scanning && selected &&
      games_browser.rows[games_browser.selected].entry.status==STORE_OK;
  bool can_recover=!games_browser.scanning && selected &&
      !games_browser.rows[games_browser.selected].hot_only &&
      game_library_entry_recoverable(
          &games_browser.rows[games_browser.selected].entry);
  bool can_replay=can_open &&
      !games_browser.rows[games_browser.selected].hot_only &&
      games_browser.rows[games_browser.selected].entry.kind==GAME_RECORD_EXACT &&
      games_browser.rows[games_browser.selected].entry.result.status!=
          SESSION_ACTIVE;
  games_browser_draw_button(gfx,theme,lay.back,tr(ui->language,T_BACK),
      games_browser.focus==2,true,theme.btnfg,UI_GLYPH_BACK,false);
  games_browser_draw_button(gfx,theme,lay.primary,
      tr(ui->language,can_recover?T_RECOVER:
         active?T_GAMES_LOAD:T_GAMES_VIEW),
      games_browser.focus==1,can_open||can_recover,theme.btnfg,
      active?UI_GLYPH_PLAY:UI_GLYPH_EYE,active);
  games_browser_draw_button(gfx,theme,lay.replay,
      tr(ui->language,T_JOURNEY_RETRY_ACTION),games_browser.focus==3,can_replay,
      theme.btnfg,UI_GLYPH_REPLAY,false);
  games_browser_draw_button(gfx,theme,lay.remove,
      tr(ui->language,games_browser.view==GAMES_SAVED?T_GAMES_DELETE:T_JOURNEY_ATTEMPTS),games_browser.focus==4,
      !games_browser.scanning&&games_browser.count>0&&games_browser.view!=JOURNEY_ATTEMPTS,
      theme.btnfg,games_browser.view==GAMES_SAVED?UI_GLYPH_TRASH:UI_GLYPH_EYE,false);
}

static bool games_browser_focus_enabled(int focus) {
  if(focus==2 || (focus>=7 && focus<=9))return true;
  if(focus==5 || focus==6)
    return games_browser_window && games_browser_page_enabled(games_browser_window,
                                                   focus==5?-1:1);
  if(games_browser.scanning||games_browser.selected>=games_browser.count)
    return false;
  const GamesRow *row=&games_browser.rows[games_browser.selected];
  if(focus==4)return games_browser.view!=JOURNEY_ATTEMPTS;
  if(focus==3)
    return !row->hot_only && row->entry.status==STORE_OK &&
           row->entry.kind==GAME_RECORD_EXACT &&
           row->entry.result.status!=SESSION_ACTIVE;
  if(games_browser.detail_open)return false;
  if(focus==0)return true;
  return focus==1 && (row->entry.status==STORE_OK ||
                       (!row->hot_only &&
                        game_library_entry_recoverable(&row->entry)));
}

static bool games_browser_activate_focus(Persistence *p,Game *game,
                                          UI *ui,Gfx *gfx) {
  switch(games_browser.focus){
    case 7: case 8: case 9:
      games_browser_change_view(p,gfx,(GamesView)(games_browser.focus-7));return true;
    case 2:
      if(games_browser.detail_open){
        games_browser.detail_open=false;
        games_browser.focus=0;
      }else if (games_browser.view==JOURNEY_ATTEMPTS) games_browser_change_view(p,gfx,games_browser.return_view==JOURNEY_RETRY?JOURNEY_RETRY:JOURNEY_WON);
      else games_browser_close(p,game,ui);
      return true;
    case 1:
    case 0:
      if(!games_browser.detail_open)
        return games_browser_activate(p,game,ui,gfx);
      return false;
    case 5:
    case 6:
      if (!games_browser_focus_enabled(games_browser.focus)) return false;
      games_browser_page(p,gfx,games_browser.focus==5?-1:1);
      return true;
    case 3:
      return games_browser_focus_enabled(3) &&
             games_browser_replay_selected(p,game,ui,gfx);
    case 4:
      if(games_browser.view==JOURNEY_ATTEMPTS)return false;
      if (games_browser.view!=GAMES_SAVED && games_browser.selected<games_browser.count) {
        games_browser.family_filter=games_browser.rows[games_browser.selected].family;
        games_browser.return_view=games_browser.view;
        games_browser_change_view(p,gfx,JOURNEY_ATTEMPTS);return true;
      }
      return games_browser_focus_enabled(4) &&
             games_browser_delete_selected(p,game,ui,gfx);
    default: return false;
  }
}

static bool games_browser_key(Persistence *p,Game *game,UI *ui,Gfx *gfx,
                               SDL_Keycode key,SDL_Keymod mod,bool repeat) {
  if (!repeat && key>=SDLK_1 && key<=SDLK_3) { games_browser_change_view(p,gfx,(GamesView)(key-SDLK_1));return true; }
  if(key==SDLK_ESCAPE){
    games_browser.focus=2;
    (void)games_browser_activate_focus(p,game,ui,gfx);
    return true;
  }
  if((games_browser.scanning || !games_browser.count) && key!=SDLK_TAB){
    if(!repeat && input_activation_key(key)){
      games_browser.focus=2;
      (void)games_browser_activate_focus(p,game,ui,gfx);
    }
    return true;
  }
  if(key==SDLK_TAB && !repeat){
    int delta=(mod & KMOD_SHIFT)?-1:1;
    for(int attempts=0;attempts<10;++attempts){
      games_browser.focus=(games_browser.focus+delta+10)%10;
      if(games_browser_focus_enabled(games_browser.focus))break;
    }
  }else if(!games_browser.detail_open &&
           (key==SDLK_UP||key==SDLK_DOWN||
            key==SDLK_PAGEUP||key==SDLK_PAGEDOWN)){
    size_t step=(key==SDLK_PAGEUP||key==SDLK_PAGEDOWN)
        ?(size_t)games_browser_layout(gfx).visible:1u;
    size_t next=games_browser.selected;
    if(key==SDLK_UP||key==SDLK_PAGEUP)
      next=next>step?next-step:0;
    else
      next=next+step<games_browser.count
          ?next+step:games_browser.count-1;
    games_browser_select(p,gfx,next);
    games_browser.focus=0;
  }else if(!repeat && key==SDLK_DELETE && games_browser_focus_enabled(4)){
    games_browser.focus=4;
    (void)games_browser_activate_focus(p,game,ui,gfx);
  }else if(!repeat && key==SDLK_r && persistence_has_save_error(p)){
    (void)persistence_retry_current(p,game,ui);
  }else if(!repeat && input_activation_key(key)){
    (void)games_browser_activate_focus(p,game,ui,gfx);
  }
  return true;
}

static bool games_browser_click(Persistence *p,Game *game,UI *ui,
                                 Gfx *gfx,int x,int y) {
  GamesBrowserLayout lay=games_browser_layout(gfx);
  for (int i=0;i<3;++i) if(point_in(lay.tabs[i],x,y)) { games_browser_change_view(p,gfx,(GamesView)i);return true; }
  if(point_in(lay.back,x,y)){
    games_browser.focus=2;
    (void)games_browser_activate_focus(p,game,ui,gfx);
    return true;
  }
  if(games_browser.scanning)return true;
  if (!games_browser.detail_open && point_in(lay.page_previous,x,y)) {
    games_browser.focus=5;
    if (games_browser_focus_enabled(5)) games_browser_page(p,gfx,-1);
    return true;
  }
  if (!games_browser.detail_open && point_in(lay.page_next,x,y)) {
    games_browser.focus=6;
    if (games_browser_focus_enabled(6)) games_browser_page(p,gfx,1);
    return true;
  }
  if(point_in(lay.replay,x,y)){
    games_browser.focus=3;
    (void)games_browser_activate_focus(p,game,ui,gfx);
  }else if(point_in(lay.remove,x,y)){
    games_browser.focus=4;
    (void)games_browser_activate_focus(p,game,ui,gfx);
  }else if(games_browser.detail_open){
    return true;
  }else if(point_in(lay.primary,x,y)){
    games_browser.focus=1;
    (void)games_browser_activate_focus(p,game,ui,gfx);
  }else if(point_in(lay.list,x,y)){
    int row=(y-lay.list.y)/lay.row_height;
    size_t index=games_browser.scroll+(size_t)row;
    if(index<games_browser.count){
      games_browser.focus=0;
      games_browser_select(p,gfx,index);
    }
  }
  return true;
}

static void games_browser_wheel(Persistence *p, Gfx *gfx, int direction) {
  if (!games_browser.count || games_browser.scanning ||
      games_browser.detail_open) return;
  size_t next = games_browser.selected;
  if (direction > 0) next = next ? next - 1 : 0;
  else if (direction < 0)
    next = next + 1 < games_browser.count ? next + 1 : next;
  games_browser_select(p, gfx, next);
}
