/*  Sudokura v1.3 development — native Sudoku in C + SDL2
    - Responsive desktop and portrait UI
    - Help & About with localized navigation
    - Notes, hints, verification and Strict/Free input
    - Classic / Strikes / Time Attack plus Daily Puzzle
    - Autosave, Continue and independent pause reasons
    - Dark/Light theme and offline language selector
    - Optional SDL2_mixer music, jingles and subtle UI feedback
    Author: santirodriguez — https://github.com/santirodriguez
    License: GPLv3
    Build:
      install make, gcc, pkg-config, SDL2, SDL2_ttf and SDL2_mixer development files
      make
*/

#if !defined(_WIN32)
  #ifndef _POSIX_C_SOURCE
  #define _POSIX_C_SOURCE 200809L
  #endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <math.h>
#include <stdint.h>
#include <limits.h>

#include <SDL2/SDL.h>
#if defined(__ANDROID__)
#include <SDL_ttf.h>
#else
#include <SDL2/SDL_ttf.h>
#endif

#if defined(_WIN32)
  #include <windows.h>
  #include <io.h>
  #include <direct.h>
  #ifndef PATH_MAX
  #define PATH_MAX MAX_PATH
  #endif
#elif defined(__APPLE__)
  #include <dirent.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #include <mach-o/dyld.h>
#else
  #include <dirent.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif
#include <errno.h>

#include "app.h"
#include "app_clock.h"
#include "desktop.h"
#include "game.h"
#include "geometry.h"
#include "version.h"
#include "i18n.h"
#include "session.h"
#include "profile.h"
#include "game_library.h"
#include "game_migration.h"
#include "save_policy.h"
#include "seed.h"
#include "store_io.h"
#include "url_launcher.h"
#if defined(__ANDROID__)
#include "android_viewport.h"
#include "android_lifecycle.h"
#endif
#include "assets/generated/flag_us.h"
#include "assets/generated/flag_ar.h"
#include "assets/generated/flag_ca.h"
#include "assets/generated/window_icon.h"
#include "assets/generated/wordmark.h"
#define N 9
#define NN 81
#define IDX(r,c) ((r)*9+(c))

/* =================== GUI & THEME =================== */
enum { FONT_CACHE_COUNT=23 };
static const int font_cache_sizes[FONT_CACHE_COUNT]={10,12,13,14,15,16,18,20,22,24,28,30,32,36,38,42,44,48,52,56,60,64,72};
typedef struct {
  SDL_Window* win;
  SDL_Renderer* ren;
  TTF_Font* fonts[FONT_CACHE_COUNT];
  TTF_Font* font_big;
  TTF_Font* font_small;
  TTF_Font* font_note;
  TTF_Font* font_cell;
  TTF_Font* font_body;
  SDL_Texture* wordmark;
  int width, height;
  int output_width, output_height;
  DesktopMetrics metrics;
  bool software_renderer;
  bool mobile_layout;
  bool renderer_ready;
  bool dirty;
  uint64_t surface_repaint_until_ms;
  char font_path[PATH_MAX];
  int restored_x, restored_y, restored_width, restored_height;
  bool restored_bounds_valid;
} Gfx;

/* Shared native gesture policy; on Android slop comes from ViewConfiguration. */
static int ui_touch_slop = 8;
static bool ui_keyboard_focus_visible = false;
static bool app_suspended = false;
#if defined(__ANDROID__)
static AndroidLifecycle app_lifecycle_state;
static bool app_lifecycle_checkpoint_failed;
#endif

typedef struct {
  SDL_Color bg, board, thin, thick, hover, sel, sel_outline, text_given, text_edit, text_wrong, boxhl, samehl, shadow, btn, btnfg, dim, title, palette_bg, palette_fg, conflict;
} Theme;

static Theme theme_dark(void){
  Theme t={
    .bg={16,18,26,255}, .board={26,30,44,255}, .thin={112,120,142,255}, .thick={150,180,255,220},
    .hover={39,46,66,160}, .sel={60,80,130,170}, .sel_outline={180,210,255,230},
    .text_given={245,248,252,255}, .text_edit={170,255,210,255}, .text_wrong={255,125,125,255},
    .boxhl={40,50,70,130}, .samehl={100,140,220,70}, .shadow={0,0,0,110},
    .btn={34,38,56,255}, .btnfg={230,230,235,255}, .dim={165,175,185,255}, .title={140,170,255,255},
    .palette_bg={32,36,54,255}, .palette_fg={230,230,235,255}, .conflict={220,60,60,80}
  };
  return t;
}
static Theme theme_light(void){
  Theme t={
    .bg={245,247,252,255}, .board={236,240,248,255}, .thin={105,115,135,255}, .thick={60,80,120,255},
    .hover={210,220,245,200}, .sel={180,200,250,160}, .sel_outline={35,55,120,230},
    .text_given={36,41,46,255}, .text_edit={0,110,85,255}, .text_wrong={200,40,40,255},
    .boxhl={200,210,235,160}, .samehl={60,100,200,50}, .shadow={0,0,0,60},
    .btn={220,226,240,255}, .btnfg={36,41,46,255}, .dim={90,100,120,255}, .title={40,70,160,255},
    .palette_bg={225,232,246,255}, .palette_fg={36,41,46,255}, .conflict={200,60,60,80}
  };
  return t;
}

typedef GameMode Mode;
typedef AppScreen Screen;
typedef AppResult Result;
typedef AppState UI;

#define SCR_TITLE APP_SCREEN_HOME
#define SCR_PLAY APP_SCREEN_PLAY
#define SCR_END APP_SCREEN_RESULT
#define SCR_HELP APP_SCREEN_HELP
#define SCR_ABOUT APP_SCREEN_ABOUT
#define RES_NONE APP_RESULT_NONE
#define RES_WIN APP_RESULT_WIN
#define RES_LOSE APP_RESULT_LOSE
#define RES_INTERRUPTED APP_RESULT_INTERRUPTED
#define PAUSE_MANUAL APP_PAUSE_MANUAL
#define PAUSE_FOCUS APP_PAUSE_FOCUS
#define PAUSE_MODAL APP_PAUSE_MODAL
#define PAUSE_HOME APP_PAUSE_HOME
#define PAUSE_END APP_PAUSE_END
#define PAUSE_USER_VISIBLE APP_PAUSE_USER_VISIBLE

typedef struct {
  bool practice;
  GameAttemptId id, parent;
  bool original_daily;
  uint16_t year;
  uint8_t month, day;
} GameReplayOrigin;

typedef enum {
  PERSISTENCE_STARTUP_DONE = 0,
  PERSISTENCE_STARTUP_LOAD,
  PERSISTENCE_STARTUP_UPGRADE,
  PERSISTENCE_STARTUP_RECONCILE
} PersistenceStartupStage;

typedef struct {
  bool enabled;
  PersistenceStartupStage startup_stage;
  Preferences preferences;
  SessionState saved;
  ProfileData profile;
  StoreWriterLock writer_lock;
  StoreLockStatus lock_status;
  StoreStatus profile_status;
  char profile_directory[PATH_MAX];
  char profile_path[PATH_MAX];
  char profile_backup_path[PATH_MAX];
  char session_path[PATH_MAX];
  char preferences_path[PATH_MAX];
  char audio_levels_path[PATH_MAX];
  char session_v12_backup_path[PATH_MAX];
  char preferences_v12_backup_path[PATH_MAX];
  char audio_v12_backup_path[PATH_MAX];
  SavePolicy save_policy;
  GameLibraryHotCache game_cache[2];
  /* Identifies the LIVE attempt; matching puzzle seeds is not sufficient. */
  GameAttemptId active_attempt_id;
  GameReplayOrigin active_replay;
  bool capture_failed;
  /* An interrupted first Save still owes its retained record/profile link. */
  unsigned keep_pending_mask;
  /* An uncertain post-rename Replay activation blocks unrelated saves. */
  bool replay_activation_unresolved;
  /* Failed Daily rollback blocks every unrelated checkpoint. */
  bool daily_activation_unresolved;
  bool load_activation_unresolved;
  Preferences replay_activation_expected_preferences;
  uint64_t last_periodic_checkpoint_ms;
} Persistence;

static bool persistence_activation_blocked(const Persistence *p) {
  return p && (p->replay_activation_unresolved ||
               p->daily_activation_unresolved || p->load_activation_unresolved);
}

/* Defined later in games_ui.inc; also used by the global Retry action. */
static bool games_browser_save_hot(Persistence *p, bool daily);
static bool games_browser_load_restore(Persistence *p);

/* Home Daily scan runs incrementally. Rendering reads only this state. */
static bool daily_lookup_scanning = false;
/* Startup recovery owns Home until explicit consent or Quit. */
static bool startup_recovery_active = false;
static bool startup_loading_active = false;

/* Native message boxes can enqueue transient focus events. The SDL shell
   advances this guard after each modal so those older events cannot pause a
   session that starts after the dialog closes. */
static void window_focus_guard_reset(void);
static void app_render_ui(Gfx *gfx, const Game *game, UI *ui);

static bool ui_pointer_pressed(SDL_Rect rect);

static uint64_t now_ms(void){ return (uint64_t)SDL_GetTicks64(); }
static double now_s(void){ return (double)now_ms()*0.001; }
static double elapsed_time(const UI*ui){
  return app_clock_elapsed_s(ui,now_ms());
}
static bool clock_pause(UI*ui,unsigned reason){
  return app_clock_pause(ui,reason,now_ms());
}
static bool clock_resume(UI*ui,unsigned reason){
  return app_clock_resume(ui,reason,now_ms());
}
static void clock_reset(UI*ui){
  app_clock_reset(ui,now_ms());
}
static bool resume_user_pause(UI*ui){
  bool changed=false;
  if(ui&&((ui->pause_reasons&PAUSE_FOCUS)!=0))changed=clock_resume(ui,PAUSE_FOCUS)||changed;
  if(ui&&((ui->pause_reasons&PAUSE_MANUAL)!=0))changed=clock_resume(ui,PAUSE_MANUAL)||changed;
  return changed;
}
static void show_toast(UI*ui,const char*msg){ snprintf(ui->toast,sizeof(ui->toast),"%s",msg); ui->toast_t0=now_s(); ui->toast_on=true; }
static void set_mode_params(UI*ui){
  ui->strikes_max=3;
  ui->time_limit_s = (ui->mode==MODE_TIME ? 10*60 : 0);
}
static void begin_fresh_play(UI*ui){
  ui->screen=SCR_PLAY; ui->prev_screen=SCR_PLAY; ui->result=RES_NONE;
  ui->mistakes=0; ui->strikes=0; ui->notes_mode=false; ui->session_open=true;
  ui->undo_count=0; ui->redo_count=0;ui->attempt_started=false;
  set_mode_params(ui); clock_reset(ui);
}
static void victory_animation_start(void);
static void victory_animation_reset(void);

static void play_input_effect(GameInputResult result,Mode mode){
  AudioEffect effect=AUDIO_EFFECT_NEUTRAL;
  if(result==GAME_INPUT_NO_CHANGE)return;
  if(result==GAME_INPUT_LOCKED||result==GAME_INPUT_STRICT_REJECTED)effect=AUDIO_EFFECT_BLOCKED;
  else if(result==GAME_INPUT_CORRECT)effect=game_mode_reveals_correctness(mode)?AUDIO_EFFECT_POSITIVE:AUDIO_EFFECT_NEUTRAL;
  else if(result==GAME_INPUT_WRONG)effect=game_mode_reveals_correctness(mode)?AUDIO_EFFECT_NEGATIVE:AUDIO_EFFECT_NEUTRAL;
  audio_play_effect(effect);
}

static void finish_terminal_action(UI*ui,uint64_t decision_ms){
  if(!ui||ui->result==RES_NONE||ui->screen==SCR_END)return;
  if(!app_clock_freeze_terminal(ui,decision_ms))return;
  if(ui->result==RES_WIN&&!ui->reduced_motion)victory_animation_start();
  else victory_animation_reset();
}

static bool apply_action_outcome(UI*ui,AppActionOutcome outcome,
                                 uint64_t decision_ms){
  play_input_effect(outcome.input,ui->mode);
  if(outcome.error&&game_mode_reveals_correctness(ui->mode))
    show_toast(ui,tr(ui->language,T_WRONG));
  else if(outcome.input==GAME_INPUT_STRICT_REJECTED)
    show_toast(ui,tr(ui->language,T_ILLEGAL));
  if(outcome.terminal)finish_terminal_action(ui,decision_ms);
  return outcome.changed||outcome.terminal;
}

static bool apply_player_input(Game*game,UI*ui,int row,int column,int value,bool notes_mode){
  AppAction action={
    .kind=notes_mode?APP_ACTION_NOTE:(value==0?APP_ACTION_CLEAR:APP_ACTION_PLACE),
    .row=row,.column=column,.value=value
  };
  uint64_t action_ms=now_ms();
  AppActionOutcome outcome=app_apply_action(
      game,ui,action,app_clock_elapsed_s(ui,action_ms));
  bool changed=apply_action_outcome(ui,outcome,action_ms);
  return changed || (action.kind==APP_ACTION_PLACE && ui->attempt_started);
}

static bool apply_history_action(Game*game,UI*ui,AppActionKind kind){
  AppAction action={.kind=kind};
  uint64_t action_ms=now_ms();
  AppActionOutcome outcome=app_apply_action(
      game,ui,action,app_clock_elapsed_s(ui,action_ms));
  if(outcome.blocked)audio_play_effect(AUDIO_EFFECT_BLOCKED);
  return apply_action_outcome(ui,outcome,action_ms);
}

static void clear_hint_preview(UI*ui){
  if(!ui)return;
  ui->hint_preview_active=false;
  ui->hint_verify_required=false;
  memset(&ui->hint_preview,0,sizeof(ui->hint_preview));
}

static bool prepare_hint_preview(const Game*game,UI*ui){
  if(!game||!app_play_interactions_allowed(ui))return false;
  HumanHint hint;
  if(!human_hint_analyze(game->puzzle,&hint))return false;
  if(hint.status==HUMAN_HINT_SOLVED)return false;
  ui->hint_verify_required=false;
  ui->hint_preview=hint;
  ui->hint_preview_active=true;
  if(hint.status==HUMAN_HINT_LOGICAL&&hint.placement.placement_cell>=0){
    ui->sel_r=hint.placement.placement_cell/9;
    ui->sel_c=hint.placement.placement_cell%9;
  }else if(hint.status==HUMAN_HINT_INVALID&&hint.contradiction_cell>=0){
    ui->sel_r=hint.contradiction_cell/9;
    ui->sel_c=hint.contradiction_cell%9;
  }
  return true;
}

static bool apply_logical_hint_action(Game*game,UI*ui){
  if(!game||!app_play_interactions_allowed(ui)||!ui->hint_preview_active||
     ui->hint_preview.status!=HUMAN_HINT_LOGICAL)return false;
  HumanStep placement=ui->hint_preview.placement;
  if(placement.placement_cell<0||placement.placement_value<1||
     placement.placement_value>9)return false;
  if(game->solution[placement.placement_cell]!=placement.placement_value){
    ui->hint_preview.status=HUMAN_HINT_STALLED;
    ui->hint_verify_required=true;
    ui->assisted=true;
    return true;
  }
  AppAction action={
    .kind=APP_ACTION_PLACE,
    .row=placement.placement_cell/9,
    .column=placement.placement_cell%9,
    .value=placement.placement_value
  };
  uint64_t action_ms=now_ms();
  AppActionOutcome outcome=app_apply_action(
      game,ui,action,app_clock_elapsed_s(ui,action_ms));
  bool changed=apply_action_outcome(ui,outcome,action_ms);
  if(outcome.changed){
    ui->assisted=true;
    clear_hint_preview(ui);
  }
  return changed;
}

static bool apply_reveal_action(Game*game,UI*ui,int row,int column){
  AppAction action={.kind=APP_ACTION_HINT,.row=row,.column=column};
  uint64_t action_ms=now_ms();
  AppActionOutcome outcome=app_apply_action(
      game,ui,action,app_clock_elapsed_s(ui,action_ms));
  if(outcome.changed){
    ui->assisted=true;
    clear_hint_preview(ui);
    show_toast(ui,tr(ui->language,T_HINT_USED));
  }
  if(outcome.terminal)finish_terminal_action(ui,action_ms);
  return outcome.changed||outcome.terminal;
}

static int apply_verify_action(Game*game,UI*ui){
  AppAction action={.kind=APP_ACTION_VERIFY};
  uint64_t action_ms=now_ms();
  AppActionOutcome outcome=app_apply_action(
      game,ui,action,app_clock_elapsed_s(ui,action_ms));
  if(outcome.revealed)ui->assisted=true;
  if(outcome.terminal)finish_terminal_action(ui,action_ms);
  clear_hint_preview(ui);
  return outcome.detail;
}

/* ===== Font discovery (robust, cross-platform) ===== */
static bool path_copy(char*destination,size_t destination_size,const char*source){
  if(!destination||destination_size==0||!source)return false;
  size_t source_size=strlen(source)+1;
  if(source_size>destination_size){destination[0]='\0';return false;}
  memcpy(destination,source,source_size);
  return true;
}

static bool path_join(char*destination,size_t destination_size,const char*directory,const char*component,char separator){
  if(!destination||destination_size==0||!directory||!component)return false;
  size_t directory_length=strlen(directory),component_length=strlen(component);
  bool needs_separator=directory_length>0&&directory[directory_length-1]!=separator;
  if(directory_length>=destination_size){destination[0]='\0';return false;}
  size_t available=destination_size-directory_length-1;
  if((needs_separator&&available==0)||component_length>available-(needs_separator?1u:0u)){
    destination[0]='\0';return false;
  }
  memcpy(destination,directory,directory_length);
  size_t offset=directory_length;
  if(needs_separator)destination[offset++]=separator;
  memcpy(destination+offset,component,component_length+1);
  return true;
}

static bool path_append(char*destination,size_t destination_size,const char*component,char separator){
  char original[PATH_MAX];
  if(!path_copy(original,sizeof(original),destination))return false;
  return path_join(destination,destination_size,original,component,separator);
}

static uint64_t next_seed(void){
  return seed_random_u64();
}

static bool local_date(int*year,int*month,int*day){
  if(!year||!month||!day)return false;
  time_t current=time(NULL);struct tm*local=localtime(&current);if(!local)return false;
  *year=local->tm_year+1900;*month=local->tm_mon+1;*day=local->tm_mday;return true;
}

static void resume_info_from_slot(AppResumeInfo*out,const ProfileSlot*slot,
                                  bool daily){
  if(!out)return;
  memset(out,0,sizeof(*out));
  const SessionState*session=profile_slot_session(slot);
  if(!session||!session_validate_runtime(session))return;
  out->present=true;
  out->can_continue=session_can_continue_runtime(session);
  out->completed=session->status!=SESSION_ACTIVE;
  out->assisted=slot->value.assisted;
  out->mode=session->mode;
  out->difficulty=session->game.difficulty;
  out->elapsed_ms=session->elapsed_ms;
  out->year=session->daily_year;
  out->month=session->daily_month;
  out->day=session->daily_day;
  if(daily){
    int year=0,month=0,day=0;
    out->today=local_date(&year,&month,&day)&&year==out->year&&
               month==out->month&&day==out->day;
  }
}

static bool journey_auto_daily(const Persistence *p) {
  return p->profile.daily.present && !p->profile.daily.value.explicitly_saved &&
      p->profile.daily.value.session.status==SESSION_ACTIVE &&
      (!p->profile.normal.present || p->profile.normal.value.explicitly_saved ||
       p->profile.normal.value.session.status!=SESSION_ACTIVE);
}

static void refresh_resume_info(Persistence*p,UI*ui){
  if(!ui)return;
  memset(&ui->normal_resume,0,sizeof(ui->normal_resume));
  memset(&ui->daily_resume,0,sizeof(ui->daily_resume));
  if(p&&p->enabled){
    resume_info_from_slot(&ui->normal_resume,&p->profile.normal,false);
    resume_info_from_slot(&ui->daily_resume,&p->profile.daily,true);
    if (p->profile.daily.present && !p->profile.daily.value.explicitly_saved &&
        p->profile.daily.value.session.status==SESSION_ACTIVE &&
        (!p->profile.normal.present || p->profile.normal.value.explicitly_saved ||
         p->profile.normal.value.session.status!=SESSION_ACTIVE))
      resume_info_from_slot(&ui->normal_resume,&p->profile.daily,true);
  }
  ui->has_session=ui->normal_resume.can_continue;
}

static bool profile_result_from_session_state(const SessionState*session,
                                              bool assisted,
                                              ProfileResult*out){
  if(!session||!out||session->status==SESSION_ACTIVE)return false;
  memset(out,0,sizeof(*out));
  out->seed=session->game.seed;
  out->generator_revision=session->game.generator_revision;
  out->difficulty=session->game.difficulty;
  out->mode=session->mode;
  out->status=session->status;
  out->assisted=assisted;
  out->is_daily=session->is_daily;
  out->elapsed_ms=session->elapsed_ms;
  out->mistakes=(uint32_t)session->mistakes;
  out->strikes=(uint32_t)session->strikes;
  out->daily_year=(uint16_t)session->daily_year;
  out->daily_month=(uint8_t)session->daily_month;
  out->daily_day=(uint8_t)session->daily_day;
  return true;
}

static void refresh_result_summary(Persistence*p,const SessionState*session,
                                   bool assisted,UI*ui){
  if(!ui)return;
  ui->result_finished_count=0;
  ui->result_best_time_available=false;
  ui->result_best_time_ms=0;
  if(!p||!p->enabled)return;
  ProfileResult reference;
  if(!profile_result_from_session_state(session,assisted,&reference))return;
  reference.practice=p->active_replay.practice;
  ProfileResultSummary summary=profile_result_summary(&p->profile,&reference);
  ui->result_finished_count=summary.finished;
  ui->result_best_time_available=summary.best_time_available;
  ui->result_best_time_ms=summary.best_time_ms;
}

static bool journey_home_dirty=true;
static struct {
  GameLibraryScanCursor cursor;
  bool scanning, available;
  uint64_t latest_utc;
  ProfileResult latest;
} journey_home_summary;

static bool record_terminal_result(Persistence*p,const SessionState*session,
                                   bool assisted,GameAttemptId id,UI*ui){
  if(!p||!p->enabled||!session||session->status==SESSION_ACTIVE)return false;
  ProfileResult result;
  if(!profile_result_from_session_state(session,assisted,&result))return false;
  result.attempt_id=id;
  result.practice=p->active_replay.practice &&
      game_attempt_id_equal(p->active_replay.id,id);
  bool inserted=false;
  if(!profile_record_result(&p->profile,&result,&inserted))return false;
  if(inserted)journey_home_dirty=true;
  if(inserted)
    save_policy_mark(&p->save_policy,SAVE_DIRTY_RESULTS,now_ms());
  refresh_result_summary(p,session,assisted,ui);
  return true;
}

static bool pref_path(char out[PATH_MAX],const char*base,const char*leaf){
  if(!out||!base||!leaf)return false;
  size_t base_length=strlen(base),leaf_length=strlen(leaf);
  if(base_length>=PATH_MAX||leaf_length>PATH_MAX-base_length-1){
    out[0]='\0';return false;
  }
  memcpy(out,base,base_length);
  memcpy(out+base_length,leaf,leaf_length+1);
  return true;
}

static void persistence_refresh_normal(Persistence*p){
  if(!p)return;
  const SessionState*normal=profile_slot_session(&p->profile.normal);
  if(normal)p->saved=*normal;else memset(&p->saved,0,sizeof(p->saved));
}

static StoreStatus persistence_write_profile_callback(void*context){
  Persistence*p=(Persistence*)context;
  if(!p||!p->enabled||p->capture_failed||p->keep_pending_mask||
     persistence_activation_blocked(p))return STORE_IO_ERROR;
  p->profile.preferences=p->preferences;
  return profile_save_runtime_file(
      p->profile_path,p->profile_backup_path,&p->profile);
}

static bool persistence_write_profile(Persistence*p){
  if(!p||!p->enabled||p->capture_failed||
     persistence_activation_blocked(p))return false;
  return save_policy_checkpoint_now(
      &p->save_policy,persistence_write_profile_callback,p,now_ms());
}

static bool persistence_flush(Persistence*p){
  if(!p||!p->enabled||p->keep_pending_mask||
     persistence_activation_blocked(p))return false;
  if(!save_policy_dirty(&p->save_policy))return true;
  return persistence_write_profile(p);
}

static bool persistence_has_save_error(const Persistence*p){
  return p&&save_policy_has_error(&p->save_policy);
}

/* A checked restore is the start of startup continuation, never permission
   to expose a partially migrated profile or enable unrelated writes. */
static void persistence_queue_restored(Persistence *p, const ProfileData *restored) {
  p->profile=*restored;
  p->profile_status=STORE_OK;
  p->enabled=false;
  p->startup_stage=PERSISTENCE_STARTUP_LOAD;
  p->active_attempt_id=(GameAttemptId){0,0};
  memset(&p->active_replay,0,sizeof(p->active_replay));
  p->capture_failed=false;
  p->replay_activation_unresolved=false;
  p->daily_activation_unresolved=false;
  p->load_activation_unresolved=false;
}

static StoreStatus persistence_restore_previous(Persistence *p) {
  if (!p || p->enabled || p->lock_status!=STORE_LOCK_ACQUIRED)
    return STORE_IO_ERROR;
  ProfileData restored;
  StoreStatus status=profile_recover_previous(
      p->profile_path,p->profile_backup_path,&restored);
  p->profile_status=status;
  if (status==STORE_OK) persistence_queue_restored(p,&restored);
  return status;
}

/* Missing copies must never be treated as a new installation when durable
   collection or migration evidence exists. Routing is read-only/cancelable. */
static StoreStatus persistence_missing_hot_recovery_route(
    const Persistence *p, GameMigrationRecoveryRoute *route,
    StoreContinue proceed, void *context) {
  if (!p || !route || p->lock_status!=STORE_LOCK_ACQUIRED ||
      p->enabled || p->profile_status!=STORE_IO_ERROR) return STORE_IO_ERROR;
  return game_migration_missing_hot_route_controlled(
      p->profile_directory,p->profile_path,p->profile_backup_path,
      route,proceed,context);
}

static StoreStatus persistence_restore_missing_hot(
    Persistence *p, GameMigrationRecoveryRoute requested,
    StoreContinue proceed, void *context) {
  GameMigrationRecoveryRoute current=GAME_MIGRATION_RECOVERY_NONE;
  StoreStatus status=persistence_missing_hot_recovery_route(
      p,&current,proceed,context);
  if (status!=STORE_OK) return status;
  if (current!=requested) return STORE_IO_ERROR;
  if (proceed && !proceed(context)) return STORE_CANCELLED;
  ProfileData restored;
  status=STORE_IO_ERROR;
  if (requested==GAME_MIGRATION_RECOVERY_IMPORT) {
    status=game_migration_restore_intent(
        p->profile_directory,p->profile_path,p->profile_backup_path,&restored);
  } else if (requested==GAME_MIGRATION_RECOVERY_COLLECTION) {
    GameMigrationRecoverySummary summary={0};
    status=game_migration_recover_collection_controlled(
        p->profile_directory,p->profile_path,p->profile_backup_path,
        &restored,&summary,proceed,context);
  }
  if (status==STORE_CANCELLED) return status;
  p->profile_status=status;
  if (status==STORE_OK) persistence_queue_restored(p,&restored);
  return status;
}

static void persistence_init_base(Persistence*p){
  if(!p)return;
  memset(p,0,sizeof(*p));
  p->writer_lock.native_handle=-1;
  p->lock_status=STORE_LOCK_ERROR;
  p->profile_status=STORE_IO_ERROR;
  profile_defaults(&p->profile);
  save_policy_init(&p->save_policy);
  p->last_periodic_checkpoint_ms=now_ms();
  p->preferences=p->profile.preferences;

  char*base=SDL_GetPrefPath("santirodriguez","Sudokura");
  if(!base)return;
  bool paths_ok=
      path_copy(p->profile_directory,sizeof(p->profile_directory),base)&&
      pref_path(p->profile_path,base,"profile.dat")&&
      pref_path(p->profile_backup_path,base,"profile.dat.bak")&&
      pref_path(p->session_path,base,"session.dat")&&
      pref_path(p->preferences_path,base,"preferences.dat")&&
      pref_path(p->audio_levels_path,base,"audio-levels.dat")&&
      pref_path(p->session_v12_backup_path,base,"session.dat.v1.2.bak")&&
      pref_path(p->preferences_v12_backup_path,base,"preferences.dat.v1.2.bak")&&
      pref_path(p->audio_v12_backup_path,base,"audio-levels.dat.v1.2.bak");
  if(!paths_ok){SDL_free(base);return;}

  p->lock_status=store_writer_lock_acquire(base,&p->writer_lock);
  if(p->lock_status!=STORE_LOCK_ACQUIRED){
    SDL_free(base);
    return;
  }
  p->startup_stage=PERSISTENCE_STARTUP_LOAD;
  SDL_free(base);
}

/* One phase per main-loop turn. Cancellation leaves completed checkpoints
   intact; reload them before retrying rather than trusting a stale hot copy. */
static bool persistence_startup_step(Persistence *p, StoreContinue proceed,
                                     void *context) {
  if (!p || p->startup_stage==PERSISTENCE_STARTUP_DONE) return true;
  if (proceed && !proceed(context)) return false;
  StoreStatus status=STORE_IO_ERROR;
  if (p->startup_stage==PERSISTENCE_STARTUP_LOAD) {

    /* Collection evidence means missing hot copies are not a fresh install. */
    if(!store_file_exists(p->profile_path) &&
       !store_file_exists(p->profile_backup_path) &&
       game_migration_has_artifacts(p->profile_directory)){
      p->profile_status=STORE_IO_ERROR;
      p->startup_stage=PERSISTENCE_STARTUP_DONE;
      return true;
    }

    ProfileLegacyPaths legacy={
      .session_path=p->session_path,
      .preferences_path=p->preferences_path,
      .audio_levels_path=p->audio_levels_path,
      .session_backup_path=p->session_v12_backup_path,
      .preferences_backup_path=p->preferences_v12_backup_path,
      .audio_levels_backup_path=p->audio_v12_backup_path
    };
    bool migrated=false;
    status=profile_load_or_migrate_v12_controlled(
        p->profile_path,p->profile_backup_path,&legacy,&p->profile,&migrated,
        proceed,context);
    (void)migrated;
  } else if (p->startup_stage==PERSISTENCE_STARTUP_UPGRADE) {
    bool upgraded=false;
    status=game_migration_upgrade_controlled(
        p->profile_directory,p->profile_path,p->profile_backup_path,
        &p->profile,&upgraded,proceed,context);
    (void)upgraded;
  } else if (p->startup_stage==PERSISTENCE_STARTUP_RECONCILE) {
    status=game_migration_reconcile_controlled(
        p->profile_directory,p->profile_path,p->profile_backup_path,
        &p->profile,proceed,context);
  }
  if (status==STORE_CANCELLED) {
    p->startup_stage=PERSISTENCE_STARTUP_LOAD;
    return false;
  }
  p->profile_status=status;
  if (status!=STORE_OK) {
    p->startup_stage=PERSISTENCE_STARTUP_DONE;
    return true;
  }
  if (p->startup_stage!=PERSISTENCE_STARTUP_RECONCILE) {
    p->startup_stage=(PersistenceStartupStage)(p->startup_stage+1);
    return false;
  }

  p->startup_stage=PERSISTENCE_STARTUP_DONE;
  p->preferences=p->profile.preferences;
  persistence_refresh_normal(p);
  save_policy_init(&p->save_policy);
  p->last_periodic_checkpoint_ms=now_ms();
  return true;
}

static void persistence_stage_preferences(Persistence*p){
  if(!p||!p->enabled)return;
  p->profile.preferences=p->preferences;
  save_policy_mark(&p->save_policy,SAVE_DIRTY_PREFERENCES,now_ms());
}

static bool save_preferences(Persistence*p,const UI*ui){
  if(!p||!p->enabled||!ui)return false;
  p->preferences.language=ui->language;
  p->preferences.dark_theme=ui->dark_theme;
  p->preferences.reduced_motion=ui->reduced_motion;
  p->preferences.strict_mode=ui->strict_mode;
  p->preferences.auto_remove_peer_notes=ui->auto_remove_peer_notes;
  persistence_stage_preferences(p);
  return true;
}

static bool capture_session(SessionState*out,const Game*game,const UI*ui,
                            uint64_t capture_ms){
  if(!out||!game||!ui)return false;
  SessionState candidate;
  memset(&candidate,0,sizeof(candidate));
  candidate.game=*game;
  candidate.mode=ui->mode;
  candidate.selected_row=ui->sel_r;
  candidate.selected_column=ui->sel_c;
  candidate.notes_mode=ui->notes_mode;
  candidate.strict_mode=ui->strict_mode;
  candidate.manual_paused=(ui->pause_reasons&PAUSE_MANUAL)!=0;
  candidate.mistakes=ui->mistakes;
  candidate.strikes=ui->strikes;
  candidate.elapsed_ms=app_clock_elapsed_ms(ui,capture_ms);
  candidate.is_daily=ui->is_daily;
  candidate.daily_year=ui->daily_year;
  candidate.daily_month=ui->daily_month;
  candidate.daily_day=ui->daily_day;
  if(ui->result==RES_WIN)candidate.status=SESSION_WON;
  else if(ui->result==RES_LOSE)candidate.status=SESSION_LOST;
  else if(ui->result==RES_INTERRUPTED)candidate.status=SESSION_INTERRUPTED;
  else if(game_mode_lost(ui->mode,ui->strikes,ui->strikes_max,
                        (double)candidate.elapsed_ms/1000.0,
                        ui->time_limit_s))candidate.status=SESSION_LOST;
  else candidate.status=game_is_solved(game)?SESSION_WON:SESSION_ACTIVE;
  if(!session_validate_runtime(&candidate))return false;
  *out=candidate;
  return true;
}

static void persistence_capture_failure(Persistence*p,const UI*ui){
  if(!p||!p->enabled)return;
  uint64_t failure_ms=now_ms();
  p->capture_failed=true;
  save_policy_mark(&p->save_policy,
                   ui&&ui->is_daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL,
                   failure_ms);
  save_policy_record_result(&p->save_policy,STORE_IO_ERROR,failure_ms);
}

static bool persistence_new_attempt_id(Persistence*p,GameAttemptId*out){
  if(!p||!out)return false;
  GameAttemptId reserved[2+SUDOKURA_RESULT_LIMIT];
  size_t count=0;
  if(p->profile.normal.present&&
     game_attempt_id_valid(p->profile.normal.attempt_id))
    reserved[count++]=p->profile.normal.attempt_id;
  if(p->profile.daily.present&&
     game_attempt_id_valid(p->profile.daily.attempt_id))
    reserved[count++]=p->profile.daily.attempt_id;
  for(uint16_t i=0;i<p->profile.result_count;++i)
    if(game_attempt_id_valid(p->profile.results[i].attempt_id))
      reserved[count++]=p->profile.results[i].attempt_id;
  return game_library_new_id(p->profile_directory,reserved,count,out);
}

static void persistence_set_replay_origin(Persistence*p,
                                          const GameLibraryRecord*record){
  if(!p)return;
  memset(&p->active_replay,0,sizeof(p->active_replay));
  if(!record||!record->practice)return;
  p->active_replay.practice=true;
  p->active_replay.id=record->id;
  p->active_replay.parent=record->parent;
  p->active_replay.original_daily=record->original_daily;
  p->active_replay.year=record->original_daily_year;
  p->active_replay.month=record->original_daily_month;
  p->active_replay.day=record->original_daily_day;
}

/* Recover ancestry once per Resume/Load, never per input event. */
static bool persistence_resolve_replay_origin(Persistence*p,
                                             const ProfileSlot*slot){
  if(!p||!slot||!slot->present)return false;
  if(!slot->retained||slot->value.session.is_daily){
    persistence_set_replay_origin(p,NULL);
    return true;
  }
  GameLibraryRecord record;
  if(game_library_load(p->profile_directory,slot->attempt_id,&record)!=STORE_OK||
     record.kind!=GAME_RECORD_EXACT||
     !game_attempt_id_equal(record.id,slot->attempt_id))return false;
  if(record.practice &&
     (record.exact.session.game.seed!=slot->value.session.game.seed||
      record.exact.session.game.generator_revision!=
          slot->value.session.game.generator_revision||
      record.result.is_daily))return false;
  persistence_set_replay_origin(p,&record);
  return true;
}

/* Reattach replay parent and original Daily provenance on every revision. */
static bool persistence_apply_replay_origin(const Persistence*p,
                                            GameLibraryRecord*record){
  if(!p||!record)return false;
  if(!p->active_replay.practice)return true;
  if(!game_attempt_id_equal(p->active_replay.id,record->id)||
     record->exact.session.is_daily)return false;
  record->practice=true;
  record->parent=p->active_replay.parent;
  record->result.practice=true;
  record->original_daily=p->active_replay.original_daily;
  record->original_daily_year=p->active_replay.year;
  record->original_daily_month=p->active_replay.month;
  record->original_daily_day=p->active_replay.day;
  return game_library_record_validate_runtime(record);
}

static bool stage_current_session(Persistence*p,const Game*game,UI*ui){
  if(p && persistence_activation_blocked(p))return false;
  if(!p||!p->enabled||!game||!ui||!ui->session_open)return false;
  if(p->profile.codec_version!=SUDOKURA_PROFILE_CONTENT_VERSION){
    persistence_capture_failure(p,ui);
    return false;
  }
  SessionState state;
  if(!capture_session(&state,game,ui,now_ms())){
    persistence_capture_failure(p,ui);
    return false;
  }
  ProfileSlot*slot=state.is_daily?&p->profile.daily:&p->profile.normal;
  bool same_identity=
      slot->present &&
      game_attempt_id_valid(p->active_attempt_id) &&
      game_attempt_id_equal(slot->attempt_id,p->active_attempt_id) &&
      slot->value.session.game.seed==state.game.seed &&
      slot->value.session.game.generator_revision==state.game.generator_revision &&
      slot->value.session.game.difficulty==state.game.difficulty &&
      slot->value.session.is_daily==state.is_daily &&
      slot->value.session.daily_year==state.daily_year &&
      slot->value.session.daily_month==state.daily_month &&
      slot->value.session.daily_day==state.daily_day;
  bool assisted=ui->assisted||(same_identity&&slot->value.assisted);
  GameAttemptId id=same_identity?slot->attempt_id:(GameAttemptId){0,0};
  uint64_t old_revision=same_identity?slot->revision:0;
  bool retained=same_identity&&slot->retained;
  bool started=ui->attempt_started||(same_identity&&slot->value.started);
  bool explicitly_saved=same_identity&&slot->value.explicitly_saved;
  bool terminal_repeat=same_identity &&
      slot->value.session.status!=SESSION_ACTIVE &&
      state.status==slot->value.session.status;
  if(!game_attempt_id_valid(id) &&
     !persistence_new_attempt_id(p,&id)){
    persistence_capture_failure(p,ui);
    return false;
  }
  if(p->active_replay.practice &&
     !game_attempt_id_valid(p->active_replay.id))
    p->active_replay.id=id;
  if(old_revision==UINT64_MAX && !terminal_repeat){
    persistence_capture_failure(p,ui);
    return false;
  }
  uint64_t next_revision=terminal_repeat?old_revision:old_revision+1;
  bool valid=same_identity
                  ? profile_slot_set_runtime(slot,&state,assisted)
                  : profile_slot_set(slot,&state,assisted);
  if(!valid){
    persistence_capture_failure(p,ui);
    return false;
  }
  slot->attempt_id=id;
  p->active_attempt_id=id;
  slot->revision=next_revision;
  unsigned dirty_bit=state.is_daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL;
  bool keep_pending=(p->keep_pending_mask&dirty_bit)!=0;
  /* A pending first Save must finish its own record transaction before
     a terminal result can publish a new retained hot pointer. */
  slot->retained=retained||
      (state.status!=SESSION_ACTIVE&&(started||state.status==SESSION_WON)&&!keep_pending)||
      p->active_replay.practice;
  if(state.status==SESSION_LOST && !started) { slot->retained=false;explicitly_saved=false; }
  slot->value.started=started;
  slot->value.explicitly_saved=explicitly_saved;
  slot->value.undo_count=ui->undo_count;
  slot->value.redo_count=ui->redo_count;
  memcpy(slot->value.undo,ui->undo,sizeof(ui->undo));
  memcpy(slot->value.redo,ui->redo,sizeof(ui->redo));

  /* Record commits precede hot pointer and recent-result publication. */
  if(slot->retained){
    GameLibraryRecord record;
    GameLibraryHotCache*cache=&p->game_cache[state.is_daily?1:0];
    if(!game_library_make_exact_runtime(
           &record,id,next_revision,&slot->value,true) ||
       !persistence_apply_replay_origin(p,&record) ||
       game_library_save_runtime(p->profile_directory,&record,cache)!=STORE_OK){
      persistence_capture_failure(p,ui);
      return false;
    }
  }
  if(!state.is_daily)p->saved=state;
  if(state.status!=SESSION_ACTIVE && (started||state.status==SESSION_WON) &&
     !record_terminal_result(p,&state,assisted,id,ui)){
    persistence_capture_failure(p,ui);
    return false;
  }
  p->capture_failed=false;
  refresh_resume_info(p,ui);
  save_policy_mark(&p->save_policy,
                   state.is_daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL,
                   now_ms());
  /* Finished outcomes are durable before result presentation or exit. */
  return state.status==SESSION_ACTIVE || persistence_flush(p);
}

/* Pencil work is meaningful without starting a scored attempt. */
static bool journey_slot_unsaved_active(const ProfileSlot *slot) {
  return slot && slot->present && slot->value.session.status==SESSION_ACTIVE &&
         !slot->value.explicitly_saved;
}

static bool journey_slot_needs_keep(const ProfileSlot *slot) {
  return journey_slot_unsaved_active(slot) &&
      (slot->value.started ||
       session_has_meaningful_progress_runtime(&slot->value.session) ||
       slot->value.undo_count || slot->value.redo_count);
}

/* Close the exact attempt only after its terminal archive is durable. A retry
   retains its own ID/parent; opening or browsing a board is not a failed attempt. */
static bool journey_interrupt_slot(Persistence *p, UI *ui, bool daily) {
  if (!p || !p->enabled || persistence_activation_blocked(p)) return false;
  ProfileSlot *slot=daily?&p->profile.daily:&p->profile.normal;
  if (!slot->present) return true;
  if (slot->value.session.status != SESSION_ACTIVE) return persistence_flush(p);
  if (p->capture_failed || p->keep_pending_mask || !persistence_flush(p))
    return false;
  bool unstarted=!slot->value.started;
  if (unstarted) {
    /* Publish a cleared hot pointer only after the checked write. Neither
       pencil work nor an untouched board is a scored Interrupted attempt. */
    ProfileData previous=p->profile, candidate=previous;
    memset(daily?&candidate.daily:&candidate.normal,0,sizeof(ProfileSlot));
    if (profile_save_runtime_verified(p->profile_path,p->profile_backup_path,
                                      &candidate)!=STORE_OK) {
      /* On a failed rename acknowledgement, only restore recognized bytes.
         The previous live snapshot remains available for a later Retry. */
      (void)profile_restore_runtime_activation(p->profile_path,&previous,&candidate);
      uint64_t failed_at=now_ms();
      save_policy_mark(&p->save_policy,daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL,failed_at);
      save_policy_record_result(&p->save_policy,STORE_IO_ERROR,failed_at);
      return false;
    }
    p->profile=candidate;
    p->game_cache[daily?1:0].valid=false;
  } else {
    if (slot->revision==UINT64_MAX) return false;
    ProfileSlot terminal=*slot;
    terminal.value.session.status=SESSION_INTERRUPTED;
    terminal.retained=true;++terminal.revision;
    GameLibraryRecord record;
    if (!game_library_make_exact_runtime(&record,terminal.attempt_id,
          terminal.revision,&terminal.value,true)) return false;
    if (slot->retained) {
      GameLibraryRecord previous;
      if (game_library_load(p->profile_directory,slot->attempt_id,&previous)!=STORE_OK) return false;
      record.practice=previous.practice;record.result.practice=previous.practice;
      record.parent=previous.parent;record.original_daily=previous.original_daily;
      record.original_daily_year=previous.original_daily_year;
      record.original_daily_month=previous.original_daily_month;
      record.original_daily_day=previous.original_daily_day;
    }
    ProfileResult terminal_result;
    if(!game_library_profile_result(&record,&terminal_result))return false;
    if (game_library_save_runtime(p->profile_directory,&record,
          &p->game_cache[daily?1:0])!=STORE_OK) return false;
    *slot=terminal;
    bool inserted=false;
    if (!profile_record_result(&p->profile,&terminal_result,&inserted)) return false;
    save_policy_mark(&p->save_policy,SAVE_DIRTY_RESULTS,now_ms());
  }
  if (ui && ui->session_open && ui->is_daily==daily) {
    ui->result=RES_INTERRUPTED;ui->session_open=false;
  }
  persistence_refresh_normal(p);refresh_resume_info(p,ui);
  if (unstarted) return true;
  save_policy_mark(&p->save_policy,daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL,now_ms());
  return persistence_flush(p);
}

static bool checkpoint_current_session(Persistence*p,const Game*game,UI*ui){
  if(p && persistence_activation_blocked(p))return false;
  if(!stage_current_session(p,game,ui))return false;
  p->last_periodic_checkpoint_ms=now_ms();
  return persistence_flush(p);
}

static bool persistence_retry_current(Persistence*p,const Game*game,UI*ui){
  if(!p)return false;
  if(p->load_activation_unresolved && !games_browser_load_restore(p))return false;
  if(persistence_activation_blocked(p))return false;
  if(p->capture_failed &&
     (!game||!ui||!ui->session_open||
      !stage_current_session(p,game,ui)))return false;
  /* Retry the actual first-retention operation, not only profile.dat.
     A plain flush would otherwise report success for an unretained slot. */
  if((p->keep_pending_mask&SAVE_DIRTY_NORMAL)!=0 &&
     !games_browser_save_hot(p,false))return false;
  if((p->keep_pending_mask&SAVE_DIRTY_DAILY)!=0 &&
     !games_browser_save_hot(p,true))return false;
  return persistence_flush(p);
}

static void persistence_begin_distinct_attempt(Persistence*p,bool daily){
  if(!p)return;
  /* A separately confirmed replacement abandons only this pending keep.
     A previously written orphan remains discoverable in Games. */
  p->keep_pending_mask&=~(daily?SAVE_DIRTY_DAILY:SAVE_DIRTY_NORMAL);
  p->active_attempt_id=(GameAttemptId){0,0};
  persistence_set_replay_origin(p,NULL);
  ProfileSlot*slot=daily?&p->profile.daily:&p->profile.normal;
  if(!slot->present)return;
  slot->attempt_id=(GameAttemptId){0,0};
  slot->revision=0;
  slot->retained=false;
}

static void restore_saved_session(Persistence*p,Game*game,UI*ui,bool daily){
  if(!p||!game||!ui||persistence_activation_blocked(p))return;
  const ProfileSlot*slot=daily?&p->profile.daily:&p->profile.normal;
  const SessionState*s=profile_slot_session(slot);
  if(!s||!session_validate_runtime(s))return;
  if(!persistence_resolve_replay_origin(p,slot)){
    show_toast(ui,tr(ui->language,T_GAMES_UNAVAILABLE));
    return;
  }
  p->active_attempt_id=slot->attempt_id;
  *game=s->game;ui->mode=s->mode;set_mode_params(ui);
  ui->sel_r=s->selected_row;ui->sel_c=s->selected_column;ui->notes_mode=s->notes_mode;
  ui->strict_mode=s->strict_mode;ui->mistakes=s->mistakes;ui->strikes=s->strikes;
  app_clock_restore(ui,s->elapsed_ms,now_ms());
  ui->pause_reasons=s->manual_paused?PAUSE_MANUAL:0;ui->session_open=false;
  bool normal_continue=session_can_continue_runtime(&p->saved);
  ui->has_session=true;
  ui->assisted=slot->value.assisted;ui->hint_preview_active=false;ui->hint_verify_required=false;
  ui->attempt_started=slot->value.started;
  ui->undo_count=slot->value.undo_count;ui->redo_count=slot->value.redo_count;
  memcpy(ui->undo,slot->value.undo,sizeof(ui->undo));
  memcpy(ui->redo,slot->value.redo,sizeof(ui->redo));
  memset(&ui->hint_preview,0,sizeof(ui->hint_preview));
  ui->is_daily=s->is_daily;ui->daily_year=s->daily_year;ui->daily_month=s->daily_month;ui->daily_day=s->daily_day;
  if(s->status==SESSION_WON){ui->result=RES_WIN;ui->pause_reasons|=PAUSE_END;}
  else if(s->status==SESSION_LOST){ui->result=RES_LOSE;ui->pause_reasons|=PAUSE_END;}
  else ui->result=RES_NONE;
  AppAction continue_action={.kind=APP_ACTION_CONTINUE};
  (void)app_apply_action(game,ui,continue_action,elapsed_time(ui));
  if(s->status!=SESSION_ACTIVE)
    (void)record_terminal_result(p,s,slot->value.assisted,
                                slot->attempt_id,ui);
  refresh_resume_info(p,ui);
  ui->has_session=normal_continue;
}

static GameGenerationResult start_new_session_base(
    Persistence*p,Game*game,UI*ui,const GameGenerationControl*control){
  if(!p||!game||!ui||persistence_activation_blocked(p))
    return GAME_GENERATION_INVALID;
  Game generated;
  GameGenerationResult result=game_generate_difficulty(
      &generated,next_seed(),p->preferences.difficulty,
      SUDOKURA_GENERATOR_REVISION,control);
  if(result!=GAME_GENERATION_OK)return result;
  *game=generated;
  ui->mode=p->preferences.mode;ui->strict_mode=p->preferences.strict_mode;
  ui->auto_remove_peer_notes=p->preferences.auto_remove_peer_notes;
  ui->assisted=false;ui->hint_preview_active=false;ui->hint_verify_required=false;
  memset(&ui->hint_preview,0,sizeof(ui->hint_preview));
  ui->is_daily=false;ui->daily_year=ui->daily_month=ui->daily_day=0;ui->sel_r=4;ui->sel_c=4;
  persistence_begin_distinct_attempt(p,false);
  begin_fresh_play(ui);(void)checkpoint_current_session(p,game,ui);
  return GAME_GENERATION_OK;
}

static GameGenerationResult start_daily_session_base(
    Persistence*p,Game*game,UI*ui,int year,int month,int day,
    const GameGenerationControl*control){
  if(!p||!game||!ui||persistence_activation_blocked(p))
    return GAME_GENERATION_INVALID;
  uint64_t seed=0;
  if(!game_daily_seed_revision(year,month,day,SUDOKURA_GENERATOR_REVISION,&seed))
    return GAME_GENERATION_INVALID;
  Game generated;
  GameGenerationResult result=game_generate_difficulty(
      &generated,seed,DIFFICULTY_MEDIUM,SUDOKURA_GENERATOR_REVISION,control);
  if(result!=GAME_GENERATION_OK)return result;
  *game=generated;
  ui->mode=MODE_CLASSIC;ui->strict_mode=p->preferences.strict_mode;
  ui->auto_remove_peer_notes=p->preferences.auto_remove_peer_notes;
  ui->assisted=false;ui->hint_preview_active=false;ui->hint_verify_required=false;
  memset(&ui->hint_preview,0,sizeof(ui->hint_preview));
  ui->is_daily=true;ui->daily_year=year;ui->daily_month=month;ui->daily_day=day;ui->sel_r=4;ui->sel_c=4;
  persistence_begin_distinct_attempt(p,true);
  begin_fresh_play(ui);(void)checkpoint_current_session(p,game,ui);
  return GAME_GENERATION_OK;
}

static bool saved_daily_matches(const Persistence*p,int year,int month,int day){
  if(!p)return false;
  const SessionState*s=profile_slot_session(&p->profile.daily);
  return s&&session_validate(s)&&s->is_daily&&
         s->daily_year==year&&s->daily_month==month&&s->daily_day==day;
}

static void restart_current_session(Persistence*p,Game*game,UI*ui){
  if(!p || persistence_activation_blocked(p))return;
  bool previous_attempt=ui->attempt_started || ui->result==RES_LOSE;
  GameLibraryRecord source;bool linked=false;
  if(previous_attempt) {
    if(ui->result==RES_NONE && (!stage_current_session(p,game,ui) ||
         !journey_interrupt_slot(p,ui,ui->is_daily)))return;
    const ProfileSlot *slot=ui->is_daily?&p->profile.daily:&p->profile.normal;
    linked=slot->present && game_library_load(p->profile_directory,slot->attempt_id,&source)==STORE_OK &&
           source.result.status!=SESSION_ACTIVE;
    if(!linked && ui->attempt_started)return;
  }
  AppAction restart_action={.kind=APP_ACTION_RESTART};
  AppActionOutcome outcome=app_apply_action(game,ui,restart_action,elapsed_time(ui));
  if(!outcome.changed)return;
  if(linked) {
    persistence_begin_distinct_attempt(p,false);
    p->active_replay=(GameReplayOrigin){.practice=true,.parent=source.id,
      .original_daily=source.original_daily,.year=source.original_daily_year,
      .month=source.original_daily_month,.day=source.original_daily_day};
    ui->is_daily=false;ui->daily_year=ui->daily_month=ui->daily_day=0;
  }
  ui->attempt_started=false;ui->assisted=false;
  ui->sel_r=4;ui->sel_c=4;ui->hint_preview_active=false;
  memset(&ui->hint_preview,0,sizeof(ui->hint_preview));
  set_mode_params(ui);clock_reset(ui);
  (void)checkpoint_current_session(p,game,ui);
}

static void go_home_base(Persistence*p,const Game*game,UI*ui,
                         bool checkpoint_already_committed){
  if(ui->session_open){
    clock_pause(ui,PAUSE_HOME);
    if(!checkpoint_already_committed)
      (void)checkpoint_current_session(p,game,ui);
  }
  if(p){
    p->active_attempt_id=(GameAttemptId){0,0};
    persistence_set_replay_origin(p,NULL);
  }
  clear_hint_preview(ui);
  ui->session_open=false;ui->screen=SCR_TITLE;ui->prev_screen=SCR_TITLE;ui->result=RES_NONE;
  ui->pause_reasons=0;ui->mode=p->preferences.mode;ui->strict_mode=p->preferences.strict_mode;
  ui->notes_mode=false;set_mode_params(ui);
}

static void open_info_from_play(Persistence*p,const Game*game,UI*ui,Screen screen){
  clock_pause(ui,PAUSE_MODAL);(void)checkpoint_current_session(p,game,ui);
  (void)app_open_aux(ui,screen);
}

static void return_from_info(Persistence*p,const Game*game,UI*ui){
  bool returning_to_play=ui&&ui->prev_screen==SCR_PLAY;
  (void)app_return_aux(ui);
  if(returning_to_play){clock_resume(ui,PAUSE_MODAL);(void)checkpoint_current_session(p,game,ui);}
}

static bool try_open_font_path(const char* path){
  if(!path) return false;
  TTF_Font* tmp = TTF_OpenFont(path, 18);
  if(tmp){ TTF_CloseFont(tmp); return true; }
  return false;
}
