#ifndef SUDOKURA_APP_H
#define SUDOKURA_APP_H

#include <stdbool.h>
#include <stdint.h>

#include "game.h"
#include "human.h"
#include "i18n.h"

typedef enum {
  APP_SCREEN_HOME = 0,
  APP_SCREEN_PLAY = 1,
  APP_SCREEN_RESULT = 2,
  APP_SCREEN_HELP = 3,
  APP_SCREEN_ABOUT = 4,
  APP_SCREEN_SETTINGS = 5,
  APP_SCREEN_GAMES = 6
} AppScreen;

typedef enum {
  APP_RESULT_NONE = 0,
  APP_RESULT_WIN = 1,
  APP_RESULT_LOSE = 2,
  APP_RESULT_INTERRUPTED = 3
} AppResult;

typedef struct {
  bool present;
  bool can_continue;
  bool completed;
  bool assisted;
  bool daily;
  bool won;
  GameMode mode;
  GameDifficulty difficulty;
  uint64_t elapsed_ms;
  int year;
  int month;
  int day;
} AppResumeInfo;

enum {
  APP_PAUSE_MANUAL = 1u << 0,
  APP_PAUSE_FOCUS = 1u << 1,
  APP_PAUSE_MODAL = 1u << 2,
  APP_PAUSE_HOME = 1u << 3,
  APP_PAUSE_END = 1u << 4
};

#define APP_PAUSE_USER_VISIBLE (APP_PAUSE_MANUAL | APP_PAUSE_FOCUS)

typedef struct {
  int sel_r, sel_c;
  bool notes_mode, strict_mode, dark_theme;
  bool reduced_motion, auto_remove_peer_notes;
  Language language;

  uint16_t undo_count, redo_count;
  GameEdit undo[SUDOKURA_HISTORY_LIMIT];
  GameEdit redo[SUDOKURA_HISTORY_LIMIT];

  int mistakes, strikes, strikes_max;
  uint64_t elapsed_ms, running_since_ms;
  double time_limit_s;
  unsigned pause_reasons;

  bool session_open, has_session, is_daily;
  bool attempt_started;
  int daily_year, daily_month, daily_day;
  AppResumeInfo normal_resume, daily_resume;
  uint32_t result_finished_count;
  bool result_best_time_available;
  uint64_t result_best_time_ms;

  char toast[96];
  double toast_t0;
  bool toast_on;

  bool generating;
  unsigned generation_attempt;
  unsigned generation_max_attempts;

  bool assisted;
  bool hint_preview_active;
  bool hint_verify_required;
  HumanHint hint_preview;

  AppScreen screen, prev_screen;
  GameMode mode;
  AppResult result;
} AppState;

typedef enum {
  APP_ACTION_PLACE = 0,
  APP_ACTION_NOTE,
  APP_ACTION_CLEAR,
  APP_ACTION_UNDO,
  APP_ACTION_REDO,
  APP_ACTION_VERIFY,
  APP_ACTION_HINT,
  APP_ACTION_RESTART,
  APP_ACTION_CONTINUE,
  APP_ACTION_NAVIGATE
} AppActionKind;

typedef struct {
  AppActionKind kind;
  int row;
  int column;
  int value;
  AppScreen target;
} AppAction;

typedef struct {
  bool changed;
  bool error;
  bool terminal;
  bool blocked;
  bool revealed;
  bool no_effect;
  GameInputResult input;
  AppResult result;
  int detail;
} AppActionOutcome;

void app_state_init(AppState *state);
bool app_screen_is_auxiliary(AppScreen screen);
bool app_pause_hides_play(const AppState *state);
bool app_play_interactions_allowed(const AppState *state);
bool app_result_context_active(const AppState *state);
bool app_open_aux(AppState *state, AppScreen screen);
bool app_return_aux(AppState *state);
bool app_navigate(AppState *state, AppScreen target);
AppActionOutcome app_check_terminal(Game *game, AppState *state,
                                    double elapsed_s);
AppActionOutcome app_apply_action(Game *game, AppState *state,
                                  AppAction action, double elapsed_s);

#endif
