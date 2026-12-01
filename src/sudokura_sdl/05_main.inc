/* =================== MAIN =================== */
static Uint32 focus_pause_event_floor_ms = 0;

static void window_focus_guard_reset(void) {
  SDL_PumpEvents();
  focus_pause_event_floor_ms = SDL_GetTicks() + 1u;
}

static DesktopWindowEvent desktop_window_event(Uint8 event) {
  switch (event) {
    case SDL_WINDOWEVENT_FOCUS_LOST:
      return DESKTOP_WINDOW_EVENT_FOCUS_LOST;
    case SDL_WINDOWEVENT_MINIMIZED:
      return DESKTOP_WINDOW_EVENT_MINIMIZED;
    case SDL_WINDOWEVENT_HIDDEN:
      return DESKTOP_WINDOW_EVENT_HIDDEN;
    default:
      return DESKTOP_WINDOW_EVENT_OTHER;
  }
}

static unsigned desktop_window_state(SDL_Window *window) {
  Uint32 flags = window ? SDL_GetWindowFlags(window) : 0;
  unsigned state = 0;
  if ((flags & SDL_WINDOW_INPUT_FOCUS) != 0)
    state |= DESKTOP_WINDOW_INPUT_FOCUS;
  if ((flags & SDL_WINDOW_MINIMIZED) != 0)
    state |= DESKTOP_WINDOW_MINIMIZED;
  if ((flags & SDL_WINDOW_HIDDEN) != 0)
    state |= DESKTOP_WINDOW_HIDDEN;
  return state;
}

static bool window_event_requires_focus_pause(const Gfx *gfx,
                                              const SDL_WindowEvent *event) {
  if (!gfx || !gfx->win || !event ||
      event->windowID != SDL_GetWindowID(gfx->win))
    return false;
  return desktop_window_event_should_pause(
      event->timestamp, focus_pause_event_floor_ms,
      desktop_window_event(event->event), desktop_window_state(gfx->win));
}

/* Android SDL 2.32.10 reports SurfaceView rotations as RESIZED. Desktop
   keeps using SIZE_CHANGED; refresh the mobile viewport for either event. */
static bool window_event_changes_surface_metrics(const Gfx *gfx, Uint8 event) {
  return event == SDL_WINDOWEVENT_SIZE_CHANGED ||
         (gfx && gfx->mobile_layout && event == SDL_WINDOWEVENT_RESIZED);
}

static bool app_handle_surface_resize(Gfx *gfx, UI *ui,
                                      const SDL_WindowEvent *event) {
  if (!gfx || !ui || !event) return false;
  if (gfx->mobile_layout) gfx->surface_repaint_until_ms=now_ms()+1500u;
  if (gfx->mobile_layout && event->event == SDL_WINDOWEVENT_RESIZED)
    return app_refresh_renderer_metrics(gfx, ui);
  return app_resize_renderer_metrics(gfx, ui, event->data1, event->data2);
}

/* Surface output can settle after the resize notification. Idle screens
   need a bounded repaint window too; never retry an unavailable renderer. */
static bool app_settle_mobile_surface(Gfx *gfx, UI *ui) {
  if (!gfx || !gfx->mobile_layout || app_suspended || !gfx->renderer_ready ||
      now_ms()>=gfx->surface_repaint_until_ms) return false;
  int w=0,h=0;
  if (SDL_GetRendererOutputSize(gfx->ren,&w,&h)!=0 || w<=0 || h<=0) {
    gfx->surface_repaint_until_ms=0;
    app_mark_renderer_unavailable(gfx,ui);
    return false;
  }
  if ((w!=gfx->output_width || h!=gfx->output_height) &&
      !app_refresh_renderer_metrics(gfx,ui)) {
    gfx->surface_repaint_until_ms=0;
    return false;
  }
  gfx->dirty=true;
  return true;
}

static bool home_focus_available(const UI *ui, int focus) {
  return focus != HOME_FOCUS_CONTINUE || ui->has_session;
}

static void home_move_focus(const UI *ui, int direction) {
  int next = home_focus;
  do {
    next = (next + direction + HOME_FOCUS_COUNT) % HOME_FOCUS_COUNT;
  } while (!home_focus_available(ui, next));
  home_focus = next;
}

/* One system-respecting tactile confirmation per accepted finger action.
   Never vibrate on finger motion or expose correctness in Classic/Daily. */
#if defined(__ANDROID__)
#include <jni.h>
#include <SDL_system.h>
static void ui_android_haptic(void) {
  JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
  if (!env) return;
  jobject activity = (jobject)SDL_AndroidGetActivity();
  if (!activity) return;
  jclass klass = (*env)->GetObjectClass(env, activity);
  if (klass) {
    jmethodID method = (*env)->GetMethodID(
        env, klass, "performSudokuraHaptic", "()V");
    if (method) (*env)->CallVoidMethod(env, activity, method);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, klass);
  } else if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
  }
  (*env)->DeleteLocalRef(env, activity);
}
#else
static void ui_android_haptic(void) {}
#endif

/* Only the native event owner reads game/persistence state. The Android UI
   submits a one-shot command bound to the currently visible fallback. */
static SDL_atomic_t renderer_recovery_token;
static SDL_atomic_t renderer_recovery_command;
static int renderer_recovery_generation;
static bool renderer_recovery_visible;
static bool renderer_recovery_save_failed;
static bool renderer_recovery_published_save_failed;
static Language renderer_recovery_language = LANG_EN;

static void renderer_recovery_submit(int generation, bool exit_requested) {
  if (generation <= 0 || generation > 0x3fffffff ||
      SDL_AtomicGet(&renderer_recovery_token) != generation) return;
  (void)SDL_AtomicCAS(&renderer_recovery_command, 0,
                    generation * 2 + (exit_requested ? 1 : 0));
}

#if defined(__ANDROID__)
JNIEXPORT void JNICALL
Java_org_sudokura_prototype_PrototypeActivity_nativeRendererRecovery(
    JNIEnv *env, jclass klass, jint generation, jboolean exit_requested) {
  (void)env;
  (void)klass;
  renderer_recovery_submit(generation, exit_requested == JNI_TRUE);
}
#endif

static bool renderer_recovery_publish(bool visible, Language language) {
#if defined(__ANDROID__)
  JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
  if (!env) return false;
  jobject activity = (jobject)SDL_AndroidGetActivity();
  if (!activity) return false;
  jclass klass = (*env)->GetObjectClass(env, activity);
  bool sent = false;
  if (klass) {
    jmethodID method = (*env)->GetMethodID(env, klass,
        "showSudokuraRendererRecovery",
        "(IZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    if (!method) {
      if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
      (*env)->DeleteLocalRef(env, klass);
      (*env)->DeleteLocalRef(env, activity);
      return false;
    }
    char message[1024];
    snprintf(message, sizeof(message), "%s%s%s",
             tr(language, T_RENDERER_RECOVERY),
             renderer_recovery_save_failed ? "\n\n" : "",
             renderer_recovery_save_failed ? tr(language, T_SAVE_FAILED) : "");
    jstring body = (*env)->NewStringUTF(env, message);
    jstring retry = body ? (*env)->NewStringUTF(env, tr(language, T_RETRY)) : NULL;
    jstring quit = retry ? (*env)->NewStringUTF(env, tr(language, T_QUIT)) : NULL;
    if (body && retry && quit && !(*env)->ExceptionCheck(env)) {
      (*env)->CallVoidMethod(env, activity, method,
                            renderer_recovery_generation,
                            visible ? JNI_TRUE : JNI_FALSE, body, retry, quit);
      sent = !(*env)->ExceptionCheck(env);
    }
    if (body) (*env)->DeleteLocalRef(env, body);
    if (retry) (*env)->DeleteLocalRef(env, retry);
    if (quit) (*env)->DeleteLocalRef(env, quit);
    (*env)->DeleteLocalRef(env, klass);
  }
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  (*env)->DeleteLocalRef(env, activity);
  return sent;
#else
  (void)visible;
  (void)language;
  return true;
#endif
}

static void renderer_recovery_sync(const Gfx *gfx, const UI *ui, bool force) {
  bool visible = gfx && ui && !gfx->renderer_ready && !app_suspended;
  Language language = ui ? ui->language : LANG_EN;
  if (!force && visible == renderer_recovery_visible &&
      (!visible || (language == renderer_recovery_language &&
                   renderer_recovery_save_failed ==
                       renderer_recovery_published_save_failed))) return;
  SDL_AtomicSet(&renderer_recovery_token, 0);
  SDL_AtomicSet(&renderer_recovery_command, 0);
  renderer_recovery_generation =
      renderer_recovery_generation >= 0x3fffffff
          ? 1 : renderer_recovery_generation + 1;
  if (visible)
    SDL_AtomicSet(&renderer_recovery_token, renderer_recovery_generation);
  if (renderer_recovery_publish(visible, language)) {
    renderer_recovery_visible = visible;
    renderer_recovery_language = language;
    renderer_recovery_published_save_failed = renderer_recovery_save_failed;
    if (!visible)
      renderer_recovery_save_failed = false;
  } else {
    SDL_AtomicSet(&renderer_recovery_token, 0);
  }
}

static void ui_button_click(void) {
  audio_play_effect(AUDIO_EFFECT_CLICK);
  if (ui_touch_replayed) ui_android_haptic();
}

static void ui_keyboard_button_feedback(const Gfx *gfx, const Game *game,
                                        const UI *ui) {
  if (!gfx || !ui || settings_open || audio_control_popup_open) return;
  SDL_Rect rect = {0, 0, 0, 0};
  if (ui->screen == SCR_TITLE) {
    AppGeometry g;
    if (!get_geometry(gfx, ui, &g)) return;
    switch (home_focus) {
      case HOME_FOCUS_MODE:
        rect = sdl_rect(g.home_mode[ui->mode]);
        break;
      case HOME_FOCUS_DIFFICULTY:
        rect = sdl_rect(g.home_difficulty[home_difficulty]);
        break;
      case HOME_FOCUS_NEW: rect = sdl_rect(g.home_primary[0]); break;
      case HOME_FOCUS_CONTINUE:
        if (ui->has_session) rect = sdl_rect(g.home_primary[1]);
        break;
      case HOME_FOCUS_DAILY: rect = sdl_rect(g.home_primary[2]); break;
      case HOME_FOCUS_GAMES: rect = home_collection_rect(&g,false); break;
      case HOME_FOCUS_JOURNEY: rect = home_collection_rect(&g,true); break;
      case HOME_FOCUS_HELP: rect = sdl_rect(g.home_secondary[1]); break;
      case HOME_FOCUS_ABOUT: rect = sdl_rect(g.home_secondary[2]); break;
      case HOME_FOCUS_SETTINGS: rect = sdl_rect(g.home_secondary[3]); break;
      case HOME_FOCUS_QUIT: rect = sdl_rect(g.home_secondary[4]); break;
      default: break;
    }
  } else if (ui->screen == SCR_PLAY && game &&
             app_play_interactions_allowed(ui) &&
             !hint_panel_interactive(ui) &&
             play_focus_enabled(game, ui, play_keyboard_focus)) {
    rect = play_focus_rect(gfx, ui, play_keyboard_focus);
  }
  if (rect.w > 0 && rect.h > 0)
    ui_feedback_keyboard_press(ui, rect);
}


static bool request_exit(Persistence *p, const Game *game, UI *ui, Gfx *g);

static bool ui_modal_open_home(Persistence *p, UI *ui, Gfx *gfx) {
  if (!p || !ui || !gfx) return false;
  AppModalRequest request = {
      .kind = APP_MODAL_RECOVERY, .action = APP_MODAL_HOME,
      .binding = ui_modal_current_binding(p, ui),
      .title = T_UNSAVED_TITLE, .body = T_UNSAVED_HOME,
      .buttons = {T_BACK, T_RETRY_SAVE}, .button_count = 2};
  return ui_modal_open_request(gfx, ui, &request);
}

static bool ui_modal_open_exit(Persistence *p, UI *ui, Gfx *gfx) {
  if (!p || !ui || !gfx) return false;
  if (p->daily_activation_unresolved)
    return games_daily_activation_offer(p,ui,gfx);
  AppModalRequest request = {
      .kind = APP_MODAL_RECOVERY, .action = APP_MODAL_EXIT,
      .binding = ui_modal_current_binding(p, ui),
      .title = T_UNSAVED_TITLE, .body = T_UNSAVED_EXIT,
      .buttons = {T_BACK, T_RETRY_SAVE, T_DISCARD}, .button_count = 3,
      .destructive_buttons = 4u};
  if (p->load_activation_unresolved) {
    request.button_count=2;request.destructive_buttons=0;
  }
  ui_pointer_cancel();
  ui_touch_cancel();
  return ui_modal_open_request(gfx, ui, &request);
}


/* Keep the live session and terminal archive in memory until every
   required persistence domain is acknowledged. Home has no discard path:
   explicit discarding remains available through the Exit gate. */
/* User navigation resolves an attempt; OS backgrounding only checkpoints. */
static bool journey_leave_prompt(Persistence *p, UI *ui, Gfx *gfx, bool exiting) {
  if (!ui->session_open || ui->result!=RES_NONE || !ui->attempt_started ||
      ui->screen!=SCR_PLAY) return false;
  AppModalRequest request={.kind=APP_MODAL_CONFIRM,
      .action=exiting?APP_MODAL_JOURNEY_EXIT:APP_MODAL_JOURNEY_HOME,
      .binding=ui_modal_current_binding(p,ui),.title=T_JOURNEY,.body=T_LEAVE_ATTEMPT,
      .buttons={T_CANCEL,T_LEAVE_SAVE,T_LEAVE_ABANDON},.button_count=3,
      .destructive_buttons=4u};
  return ui_modal_open_request(gfx,ui,&request);
}

static bool journey_continue_daily(const Persistence *p) {
  return p->profile.daily.present && !p->profile.daily.value.explicitly_saved &&
      p->profile.daily.value.session.status==SESSION_ACTIVE &&
      (!p->profile.normal.present || p->profile.normal.value.explicitly_saved ||
       p->profile.normal.value.session.status!=SESSION_ACTIVE);
}

typedef enum {
  JOURNEY_SWITCH_NEW, JOURNEY_SWITCH_TODAY, JOURNEY_SWITCH_OLDER
} JourneySwitchTarget;

typedef struct {
  bool active, retry, source_daily, target_present;
  JourneySwitchTarget target;
  GameAttemptId source_id, target_id, archive_id;
  uint64_t source_revision, target_revision, archive_revision;
  AppModalBinding binding;
  int year, month, day;
} JourneySwitch;
static JourneySwitch journey_switch;

static bool journey_switch_open(Persistence *p,UI *ui,Gfx *gfx) {
  AppModalRequest request={.kind=APP_MODAL_CONFIRM,.action=APP_MODAL_JOURNEY_SWITCH,
    .binding=ui_modal_current_binding(p,ui),.title=T_JOURNEY,.body=T_LEAVE_ATTEMPT,
    .buttons={T_CANCEL,T_LEAVE_SAVE,T_LEAVE_ABANDON},.button_count=3,.destructive_buttons=4u};
  if (journey_switch.retry) {
    request.kind=APP_MODAL_RECOVERY;request.title=T_STORAGE_ERROR;
    request.body=T_GAMES_RETRY_SAVE_PROMPT;
    request.buttons[0]=T_BACK;request.buttons[1]=T_RETRY_SAVE;
    request.button_count=2;request.destructive_buttons=0;
  }
  journey_switch.binding=request.binding;
  journey_switch.active=ui_modal_open_request(gfx,ui,&request);
  return journey_switch.active;
}

/* Bind both hot identities, and an exact archive when resuming one. */
static bool journey_switch_offer(Persistence *p,UI *ui,Gfx *gfx,bool source_daily,
                                 JourneySwitchTarget target,
                                 const GameLibraryEntry *archive,
                                 int year,int month,int day) {
  if (!p || !p->enabled || !ui || !gfx || persistence_activation_blocked(p))
    return true;
  if (target!=JOURNEY_SWITCH_NEW) {
    int y=0,m=0,d=0;
    if (!local_date(&y,&m,&d) || y!=year || m!=month || d!=day) {
      (void)ui_modal_message(gfx,ui,T_DAILY,T_DAILY_DATE_CHANGED);
      return true;
    }
  }
  const ProfileSlot *source=source_daily?&p->profile.daily:&p->profile.normal;
  if (!journey_slot_unsaved_active(source)) return false;
  if (!journey_slot_needs_keep(source)) {
    if (journey_interrupt_slot(p,ui,source_daily)) return false;
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);return true;
  }
  const ProfileSlot *dest=target==JOURNEY_SWITCH_NEW?&p->profile.normal:&p->profile.daily;
  journey_switch=(JourneySwitch){.source_daily=source_daily,.target=target,
    .source_id=source->attempt_id,.source_revision=source->revision,
    .target_present=dest->present,.target_id=dest->attempt_id,.target_revision=dest->revision,
    .year=year,.month=month,.day=day};
  if (archive) {
    journey_switch.archive_id=archive->id;
    journey_switch.archive_revision=archive->revision;
  }
  (void)journey_switch_open(p,ui,gfx);
  return true;
}

static bool journey_other_auto_offer(Persistence *p,UI *ui,Gfx *gfx) {
  return journey_switch_offer(p,ui,gfx,true,JOURNEY_SWITCH_NEW,NULL,0,0,0);
}

static bool go_home_checked(Persistence *p, const Game *game, UI *ui, Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx) return false;
  bool checkpointed = ui->session_open
      ? checkpoint_current_session(p, game, ui)
      : persistence_flush(p);
  if (!save_policy_transition_ready(&p->save_policy, checkpointed)) {
    (void)ui_modal_open_home(p, ui, gfx);
    return false;
  }
  if(journey_leave_prompt(p,ui,gfx,false))return false;
  go_home(p, game, ui);
  return true;
}

static void home_set_language(Persistence *p, UI *ui, Language language) {
  ui->language = language;
  (void)save_preferences(p, ui);
}

static void home_cycle_language(Persistence *p, UI *ui, int delta) {
  int next = ((int)ui->language + delta + LANG_COUNT) % LANG_COUNT;
  home_set_language(p, ui, (Language)next);
}

static void home_set_mode(Persistence *p, UI *ui, Mode mode) {
  ui->mode = mode;
  p->preferences.mode = mode;
  set_mode_params(ui);
  (void)save_preferences(p, ui);
}

static void home_cycle_mode(Persistence *p, UI *ui, int delta) {
  home_set_mode(p, ui, (Mode)(((int)ui->mode + delta + 3) % 3));
}

static void home_set_difficulty(Persistence *p, UI *ui,
                                GameDifficulty difficulty) {
  home_difficulty = difficulty;
  p->preferences.difficulty = difficulty;
  (void)save_preferences(p, ui);
}

static void home_cycle_difficulty(Persistence *p, UI *ui, int delta) {
  home_set_difficulty(
      p, ui,
      (GameDifficulty)(((int)home_difficulty + delta + DIFFICULTY_COUNT) %
                       DIFFICULTY_COUNT));
}

static void verify_current_entries(Persistence *p, Game *game, UI *ui) {
  if (!game || !ui) return;
  int incorrect = apply_verify_action(game, ui);
  if (p) (void)stage_current_session(p, game, ui);
  if (incorrect == 0) {
    show_toast(ui, tr(ui->language, T_NO_CONFLICTS));
  } else {
    char message[64];
    snprintf(message, sizeof(message), tr(ui->language, T_CONFLICTS),
             incorrect);
    show_toast(ui, message);
  }
}

static bool apply_current_logic_hint(Persistence *p, Game *game, UI *ui) {
  if (!apply_logical_hint_action(game, ui)) return false;
  if (p) (void)stage_current_session(p, game, ui);
  return true;
}

static bool reveal_selected_cell(Persistence *p, Game *game, UI *ui) {
  if (!game || !ui) return false;
  if (!apply_reveal_action(game, ui, ui->sel_r, ui->sel_c)) return false;
  if (p) (void)stage_current_session(p, game, ui);
  return true;
}

typedef struct {
  Gfx *gfx;
  Game *game;
  UI *ui;
  unsigned rendered_attempt;
} GenerationUiContext;

/* Inspect, do not consume, events owned by the main loop. A bounded full
   snapshot cancels conservatively rather than drawing past a hidden event. */
static bool generation_context_interrupted(const Gfx *gfx) {
  if (!gfx || !gfx->renderer_ready || !gfx->win || app_suspended ||
      SDL_HasEvent(SDL_RENDER_DEVICE_RESET) ||
      SDL_HasEvent(SDL_RENDER_TARGETS_RESET)) return true;
  SDL_Event pending[32];
  int count=SDL_PeepEvents(pending,32,SDL_PEEKEVENT,
                            SDL_WINDOWEVENT,SDL_WINDOWEVENT);
  if (count<0 || count==32) return true;
  Uint32 window_id=SDL_GetWindowID(gfx->win);
  for (int i=0;i<count;++i) {
    if (pending[i].window.windowID!=window_id) continue;
    switch (pending[i].window.event) {
      case SDL_WINDOWEVENT_FOCUS_LOST:
      case SDL_WINDOWEVENT_HIDDEN:
      case SDL_WINDOWEVENT_MINIMIZED:
      case SDL_WINDOWEVENT_SIZE_CHANGED:
      case SDL_WINDOWEVENT_RESIZED:
      case SDL_WINDOWEVENT_MOVED:
      case SDL_WINDOWEVENT_MAXIMIZED:
      case SDL_WINDOWEVENT_RESTORED:
      case SDL_WINDOWEVENT_DISPLAY_CHANGED:
        return true;
      default: break;
    }
  }
  return false;
}

static bool generation_back_pending(void) {
  SDL_Event pending[32];
  int count=SDL_PeepEvents(pending,32,SDL_PEEKEVENT,SDL_KEYDOWN,SDL_KEYDOWN);
  if (count<0 || count==32) return true;
  for (int i=0;i<count;++i)
    if (!pending[i].key.repeat &&
        (pending[i].key.keysym.sym==SDLK_ESCAPE ||
         pending[i].key.keysym.sym==SDLK_AC_BACK)) return true;
  return false;
}

static bool generation_cancel_context(bool lost_context) {
  ui_modal_invalidate();
  ui_pointer_cancel();ui_touch_cancel();ui_audio_control_cancel_interaction();
  if (lost_context) audio_set_focus_paused(true);
  /* Leave focus pause/checkpoint/renderer changes to the queued event's
     existing owner; pre-acquiring its pause would skip its checked save. */
  return false;
}

static bool generation_ui_continue(void *userdata, unsigned attempt,
                                   unsigned max_attempts) {
  GenerationUiContext *context = (GenerationUiContext *)userdata;
  if (!context || !context->gfx || !context->ui) return false;

  SDL_PumpEvents();
#if defined(__ANDROID__)
  SDL_Event pending_app[8];
  int count;
  while ((count = SDL_PeepEvents(pending_app, 8, SDL_GETEVENT,
                                 SDL_APP_TERMINATING,
                                 SDL_APP_DIDENTERFOREGROUND)) > 0) {
    bool interrupted=false;
    for (int i = 0; i < count; ++i) {
      (void)ui_handle_android_lifecycle_event(&pending_app[i]);
      interrupted=interrupted || app_suspended ||
          pending_app[i].type==SDL_APP_TERMINATING;
    }
    /* Process the complete fetched batch, but never continue a candidate
       after background even if foreground followed in that same batch. */
    if (interrupted) return generation_cancel_context(true);
  }
  if (count < 0 || app_suspended) return generation_cancel_context(true);
#endif
  if (generation_context_interrupted(context->gfx))
    return generation_cancel_context(true);
  if (SDL_HasEvent(SDL_QUIT) || generation_back_pending())
    return generation_cancel_context(false);
  const Uint8 *keys = SDL_GetKeyboardState(NULL);
  if (keys && keys[SDL_SCANCODE_ESCAPE]) return generation_cancel_context(false);

  unsigned shown_attempt = attempt + 1u;
  if (context->rendered_attempt != shown_attempt) {
    context->rendered_attempt = shown_attempt;
    context->ui->generation_attempt = shown_attempt;
    context->ui->generation_max_attempts = max_attempts;
    app_frame(context->gfx, context->game, context->ui);
  }
  return true;
}

static GameGenerationResult generate_normal_with_ui(
    Persistence *p, Game *game, UI *ui, Gfx *g) {
  if (!p || !game || !ui || !g) return GAME_GENERATION_INVALID;
  GenerationUiContext context = {g, game, ui, 0};
  GameGenerationControl control = {generation_ui_continue, &context};
  ui->generating = true;
  ui->generation_attempt = 1;
  ui->generation_max_attempts =
      game_generation_attempt_budget(p->preferences.difficulty);
  /* The first generation callback handles queued context loss before draw. */
  GameGenerationResult result = start_new_session(p, game, ui, &control);
  if (result == GAME_GENERATION_CANCELLED &&
      !SDL_HasEvent(SDL_QUIT))
    SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYUP);
  ui->generating = false;
  ui->generation_attempt = 0;
  ui->generation_max_attempts = 0;
  return result;
}

static GameGenerationResult generate_daily_with_ui(
    Persistence *p, Game *game, UI *ui, Gfx *g,
    int year, int month, int day) {
  if (!p || !game || !ui || !g) return GAME_GENERATION_INVALID;
  GenerationUiContext context = {g, game, ui, 0};
  GameGenerationControl control = {generation_ui_continue, &context};
  ui->generating = true;
  ui->generation_attempt = 1;
  ui->generation_max_attempts =
      game_generation_attempt_budget(DIFFICULTY_MEDIUM);
  /* The first generation callback handles queued context loss before draw. */
  GameGenerationResult result =
      start_daily_session(p, game, ui, year, month, day, &control);
  if (result == GAME_GENERATION_CANCELLED &&
      !SDL_HasEvent(SDL_QUIT))
    SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYUP);
  ui->generating = false;
  ui->generation_attempt = 0;
  ui->generation_max_attempts = 0;
  return result;
}

static bool start_new_game_with_ui(Persistence *p, Game *game, UI *ui,
                                   Gfx *g) {
  GameGenerationResult result = generate_normal_with_ui(p, game, ui, g);
  if (result == GAME_GENERATION_OK) return true;
  if (result == GAME_GENERATION_CANCELLED) {
    show_toast(ui, tr(ui->language, T_GENERATION_CANCELLED));
    return false;
  }
  if (result != GAME_GENERATION_EXHAUSTED) {
    (void)ui_modal_message(g, ui, T_GENERATION_FAILED, T_PROFILE_IO_ERROR);
    return false;
  }
  /* The old session is still valid. Retry requires a fresh SDL choice. */
  (void)new_game_open_generation_retry(p, ui, g);
  return false;
}

static bool start_daily_game_with_ui(Persistence *p, Game *game, UI *ui,
                                     Gfx *g, int year, int month, int day) {
  GameGenerationResult result =
      generate_daily_with_ui(p, game, ui, g, year, month, day);
  if (result == GAME_GENERATION_OK) return true;
  if (result == GAME_GENERATION_CANCELLED) {
    show_toast(ui, tr(ui->language, T_GENERATION_CANCELLED));
    return false;
  }
  (void)ui_modal_message(g, ui, T_GENERATION_FAILED,
                         T_GENERATION_FAILED_BODY);
  return false;
}

static void home_new_game(Persistence *p, Game *game, UI *ui, Gfx *g) {
  if(journey_other_auto_offer(p,ui,g))return;
  new_game_requested(p, game, ui, g);
}

typedef struct {
  GameLibraryScanCursor cursor;
  GameDailyLookup lookup;
  int year, month, day;
  StoreStatus status;
  bool active;
} HomeDailyScan;
static HomeDailyScan home_daily_scan;

/* The UI owner snapshots today's date and the departing Daily slot before
   offering a choice. A queued decision cannot silently cross midnight. */
typedef struct {
  bool active, slot_present;
  int year, month, day;
  int older_year, older_month, older_day;
  GameAttemptId slot_id;
  uint64_t revision;
} HomeDailyIntent;
static HomeDailyIntent home_daily_intent;

/* A completed no-match scan may defer only its departing-slot retention.
   Never store a profile candidate or skip the checked retention writer. */
typedef struct {
  bool active, slot_present, slot_retained;
  GameAttemptId slot_id;
  uint64_t revision;
  int year, month, day;
} HomeDailyRollover;
static HomeDailyRollover home_daily_rollover;

/* Explicit recovery of one validated previous Daily archive copy. Never
   bind a catalogue row position or infer identity from the active board. */
typedef struct {
  bool active, hot_present;
  GameLibraryEntry entry;
  GameAttemptId hot_id;
  uint64_t hot_revision;
  int year, month, day;
} HomeDailyRecovery;
static HomeDailyRecovery home_daily_recovery;

static AppModalBinding home_daily_recovery_modal_binding(
    const Persistence *p, const UI *ui) {
  AppModalBinding binding=ui_modal_current_binding(p,ui);
  binding.key_hi=binding.key_lo=binding.revision=0;
  if (home_daily_recovery.active) {
    binding.key_hi=home_daily_recovery.entry.id.high;
    binding.key_lo=home_daily_recovery.entry.id.low;
    binding.revision=home_daily_recovery.entry.revision;
  }
  return binding;
}

static bool home_daily_recovery_valid(const Persistence *p, const UI *ui) {
  if (!p || !p->enabled || !ui || ui->screen!=SCR_TITLE ||
      !home_daily_recovery.active || persistence_activation_blocked(p))
    return false;
  int y=0,m=0,d=0;
  if (!local_date(&y,&m,&d) ||
      y!=home_daily_recovery.year || m!=home_daily_recovery.month ||
      d!=home_daily_recovery.day)
    return false;
  const ProfileSlot *hot=&p->profile.daily;
  return hot->present==home_daily_recovery.hot_present &&
      (!hot->present ||
       (game_attempt_id_equal(hot->attempt_id,home_daily_recovery.hot_id) &&
        hot->revision==home_daily_recovery.hot_revision));
}

static bool home_daily_intent_valid(const Persistence *p, const UI *ui) {
  if (!p || !p->enabled || !ui || ui->screen!=SCR_TITLE ||
      !home_daily_intent.active || persistence_activation_blocked(p))
    return false;
  int y=0,m=0,d=0;
  if (!local_date(&y,&m,&d) || y!=home_daily_intent.year ||
      m!=home_daily_intent.month || d!=home_daily_intent.day)
    return false;
  const ProfileSlot *slot=&p->profile.daily;
  return slot->present==home_daily_intent.slot_present &&
      (!slot->present ||
       (game_attempt_id_equal(slot->attempt_id,home_daily_intent.slot_id) &&
        slot->revision==home_daily_intent.revision));
}

static HomeDailyIntent home_daily_capture_intent(const Persistence *p,
                                                  int y,int m,int d) {
  HomeDailyIntent intent={0};
  intent.active=true;
  intent.year=y;intent.month=m;intent.day=d;
  if (p && p->profile.daily.present) {
    const ProfileSlot *slot=&p->profile.daily;
    intent.slot_present=true;
    intent.slot_id=slot->attempt_id;
    intent.revision=slot->revision;
    const SessionState *saved=profile_slot_session(slot);
    if (saved) {
      intent.older_year=saved->daily_year;
      intent.older_month=saved->daily_month;
      intent.older_day=saved->daily_day;
    }
  }
  return intent;
}

static bool ui_pointer_busy(void) { return home_daily_scan.active; }

static void home_daily_cancel(void) {
  game_library_scan_close(&home_daily_scan.cursor);
  memset(&home_daily_scan, 0, sizeof(home_daily_scan));
  daily_lookup_scanning = false;
}
static bool home_daily_visit(const GameLibraryEntry *entry, void *context) {
  HomeDailyScan *scan = (HomeDailyScan *)context;
  game_library_daily_lookup_consider(&scan->lookup, entry,
                                     scan->year, scan->month, scan->day);
  return true;
}
static void home_daily_warning(Game *game, UI *ui, Gfx *gfx, TextKey key) {
  (void)game;
  (void)ui_modal_message(gfx, ui, T_DAILY, key);
}

/* The chosen calendar date and hot-slot revision must still be current
   before any retry; the modal binding independently guards its UI generation. */
static bool home_daily_rollover_valid(const Persistence *p, const UI *ui) {
  if (!p || !p->enabled || !ui || ui->screen!=SCR_TITLE ||
      !home_daily_rollover.active || persistence_activation_blocked(p))
    return false;
  int year=0,month=0,day=0;
  if (!local_date(&year,&month,&day) ||
      year!=home_daily_rollover.year ||
      month!=home_daily_rollover.month ||
      day!=home_daily_rollover.day)
    return false;
  const ProfileSlot *slot=&p->profile.daily;
  return slot->present==home_daily_rollover.slot_present &&
      (!slot->present ||
       (game_attempt_id_equal(slot->attempt_id,home_daily_rollover.slot_id) &&
        slot->revision==home_daily_rollover.revision &&
        slot->retained==home_daily_rollover.slot_retained));
}

/* The retained writer may advance the same slot revision during this exact
   owner-thread operation. Adopt only that monotonic transition; never an ID
   replacement, revision rollback or loss of a previously retained link. */
static bool home_daily_rollover_refresh_after_write(const Persistence *p) {
  if (!p || !home_daily_rollover.active) return false;
  const ProfileSlot *slot=&p->profile.daily;
  if (slot->present!=home_daily_rollover.slot_present) return false;
  if (slot->present) {
    if (!game_attempt_id_equal(slot->attempt_id,home_daily_rollover.slot_id) ||
        slot->revision<home_daily_rollover.revision ||
        (home_daily_rollover.slot_retained && !slot->retained))
      return false;
    home_daily_rollover.revision=slot->revision;
    home_daily_rollover.slot_retained=slot->retained;
  }
  return true;
}

static void home_daily_rollover_attempt(Persistence *p, Game *game, UI *ui,
                                        Gfx *gfx, bool retry) {
  if (!p || !game || !ui || !gfx || !home_daily_rollover_valid(p,ui)) {
    home_daily_rollover.active=false;
    return;
  }
  const int year=home_daily_rollover.year;
  const int month=home_daily_rollover.month;
  const int day=home_daily_rollover.day;
  /* Preserve the existing pending-keep retry semantics, including a
     previous write whose rename succeeded without an acknowledged sync. */
  if (retry && (p->capture_failed || p->keep_pending_mask))
    (void)persistence_retry_current(p,game,ui);
  if (!home_daily_rollover_refresh_after_write(p)) {
    home_daily_rollover.active=false;
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  bool retained=games_browser_retain_daily_for_rollover(p);
  if (!home_daily_rollover_refresh_after_write(p) ||
      !home_daily_rollover_valid(p,ui)) {
    home_daily_rollover.active=false;
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
    return;
  }
  if (retained && !p->capture_failed && p->keep_pending_mask==0 &&
      !save_policy_dirty(&p->save_policy)) {
    home_daily_rollover.active=false;
    victory_animation_reset();
    (void)start_daily_game_with_ui(p,game,ui,gfx,year,month,day);
    return;
  }
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY,
      .action=APP_MODAL_DAILY_ROLLOVER_RETRY,
      .binding=ui_modal_daily_binding(p,ui),
      .title=T_UNSAVED_TITLE,.body=T_DAILY_SAVE_RETRY_PROMPT,
      .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
  if (!ui_modal_open_request(gfx,ui,&request)) {
    home_daily_rollover.active=false;
    show_toast(ui,tr(ui->language,T_SAVE_FAILED));
  }
}

static void home_daily_rollover_begin(Persistence *p, Game *game,
                                      UI *ui, Gfx *gfx,
                                      int year, int month, int day) {
  home_daily_rollover=(HomeDailyRollover){0};
  if (!p || !p->enabled || !ui || ui->screen!=SCR_TITLE) return;
  home_daily_rollover.active=true;
  home_daily_rollover.year=year;
  home_daily_rollover.month=month;
  home_daily_rollover.day=day;
  const ProfileSlot *slot=&p->profile.daily;
  home_daily_rollover.slot_present=slot->present;
  if (slot->present) {
    home_daily_rollover.slot_id=slot->attempt_id;
    home_daily_rollover.revision=slot->revision;
    home_daily_rollover.slot_retained=slot->retained;
  }
  home_daily_rollover_attempt(p,game,ui,gfx,false);
}

/* Retry executes only from an exact, still-valid SDL-owner result. */
static void home_daily_rollover_dispatch(Persistence *p, Game *game,
                                         UI *ui, Gfx *gfx,
                                         const AppModalResult *choice) {
  if (!choice || choice->action!=APP_MODAL_DAILY_ROLLOVER_RETRY)
    return;
  if (choice->resolution!=APP_MODAL_CHOSEN || choice->button!=1 ||
      !app_modal_binding_equal(choice->binding,
                              ui_modal_daily_binding(p,ui)) ||
      !home_daily_rollover_valid(p,ui)) {
    home_daily_rollover.active=false;
    return;
  }
  home_daily_rollover_attempt(p,game,ui,gfx,true);
}

/* Read-only canonical preview before offering recovery. The selected
   previous copy is revalidated again after explicit confirmation. */
static bool home_daily_offer_recovery(Persistence *p, UI *ui, Gfx *gfx,
                                      const GameLibraryEntry *entry,
                                      int year,int month,int day) {
  if (!p || !ui || !gfx || !game_library_entry_recoverable(entry) ||
      !game_library_is_original_daily_on(entry,year,month,day))
    return false;
  GameLibraryRecord previous;
  if (game_library_load_previous(p->profile_directory,entry->id,&previous)
          != STORE_OK ||
      previous.revision!=entry->revision ||
      previous.kind!=entry->kind ||
      previous.result.status!=entry->result.status ||
      previous.practice || !previous.original_daily ||
      !previous.result.is_daily || previous.result.practice ||
      previous.result.daily_year!=(uint16_t)year ||
      previous.result.daily_month!=(uint8_t)month ||
      previous.result.daily_day!=(uint8_t)day)
    return false;
  HomeDailyRecovery pending={0};
  pending.active=true;
  pending.entry=*entry;
  pending.year=year;pending.month=month;pending.day=day;
  pending.hot_present=p->profile.daily.present;
  if (pending.hot_present) {
    pending.hot_id=p->profile.daily.attempt_id;
    pending.hot_revision=p->profile.daily.revision;
  }
  home_daily_recovery=pending;
  AppModalRequest request={
      .kind=APP_MODAL_CONFIRM,
      .action=APP_MODAL_DAILY_RECOVER_PREVIOUS,
      .binding=home_daily_recovery_modal_binding(p,ui),
      .title=T_DAILY,.body=T_DAILY_RECOVER_PREVIOUS,
      .buttons={T_CANCEL,T_RECOVER},.button_count=2,
      .destructive_buttons=2u};
  if (ui_modal_open_request(gfx,ui,&request)) return true;
  home_daily_recovery.active=false;
  return false;
}
static void home_daily_finish(Persistence *p, Game *game, UI *ui, Gfx *gfx) {
  const HomeDailyScan scan = home_daily_scan;
  home_daily_cancel();
  int y=0,m=0,d=0;
  if (!local_date(&y,&m,&d) || y!=scan.year || m!=scan.month || d!=scan.day) {
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
    return;
  }
  const ProfileSlot *hot=&p->profile.daily;
  const SessionState *saved=profile_slot_session(hot);
  bool hot_today=saved && saved_daily_matches(p,y,m,d);
  if (scan.status!=STORE_OK || scan.lookup.uncertain) {
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  if (scan.lookup.matching_attempts>1u ||
      (hot_today && scan.lookup.matching_attempts &&
       !game_attempt_id_equal(hot->attempt_id,scan.lookup.match.id))) {
    home_daily_warning(game,ui,gfx,T_DAILY_DUPLICATE);
    return;
  }
  if (hot_today) {
    StoreStatus receipt=game_library_receipt_status(p->profile_directory,
                                                     hot->attempt_id);
    if (receipt!=STORE_NOT_FOUND) {
      home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
      return;
    }
    if (scan.lookup.matching_attempts &&
        (scan.lookup.match.status!=STORE_OK ||
         scan.lookup.match.revision>hot->revision)) {
      /* A valid older copy is offered for explicit recovery below. */
    } else {
      if (saved->status==SESSION_ACTIVE) {
        if (journey_switch_offer(p,ui,gfx,false,JOURNEY_SWITCH_TODAY,NULL,y,m,d)) return;
        restore_saved_session(p,game,ui,true);
      }
      else if (!games_browser_open_focused(p,game,ui,gfx,hot->attempt_id,true))
        home_daily_warning(game,ui,gfx,T_GAMES_UNAVAILABLE);
      return;
    }
  }
  if (scan.lookup.matching_attempts) {
    GameLibraryEntry entry=scan.lookup.match;
    if (entry.status!=STORE_OK) {
      if (entry.previous_status!=STORE_OK) {
        home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
        return;
      }
      /* Consent is asynchronous; the current hot slot and the validated
         previous archive are checked again before any disk mutation. */
      if (!home_daily_offer_recovery(p,ui,gfx,&entry,y,m,d))
        home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
      return;
    }
    if (entry.result.status==SESSION_ACTIVE) {
      if (journey_switch_offer(p,ui,gfx,false,JOURNEY_SWITCH_TODAY,&entry,y,m,d)) return;
      if (journey_slot_needs_keep(&p->profile.daily) &&
          !game_attempt_id_equal(p->profile.daily.attempt_id,entry.id) &&
          journey_switch_offer(p,ui,gfx,true,JOURNEY_SWITCH_TODAY,&entry,y,m,d)) return;
      (void)games_browser_resume_daily(p,game,ui,gfx,entry.id,entry.revision,y,m,d);
    } else {
      /* The original finished Daily remains read-only; no new attempt. */
      if (!games_browser_open_focused(p,game,ui,gfx,entry.id,true))
        home_daily_warning(game,ui,gfx,T_GAMES_UNAVAILABLE);
    }
    return;
  }
  /* Preserve the departing original with one checked write per SDL event.
     A failed retention leaves Home active with safe Back/Retry. */
  if (journey_switch_offer(p,ui,gfx,false,JOURNEY_SWITCH_TODAY,NULL,y,m,d)) return;
  if (journey_slot_needs_keep(&p->profile.daily) &&
      journey_switch_offer(p,ui,gfx,true,JOURNEY_SWITCH_TODAY,NULL,y,m,d)) return;
  home_daily_rollover_begin(p,game,ui,gfx,y,m,d);
}
/* Only an explicitly chosen, still-bound modal may restore the backup.
   An incompatible/healthy newer primary or changed backup aborts safely. */
static void home_daily_recover_confirmed(Persistence *p, Game *game,
                                         UI *ui, Gfx *gfx,
                                         const AppModalResult *choice) {
  if (!p || !game || !ui || !gfx || !choice ||
      choice->resolution!=APP_MODAL_CHOSEN ||
      choice->action!=APP_MODAL_DAILY_RECOVER_PREVIOUS ||
      choice->button!=1)
    return;
  if (!home_daily_recovery_valid(p,ui) ||
      !app_modal_binding_equal(choice->binding,
          home_daily_recovery_modal_binding(p,ui))) {
    home_daily_recovery.active=false;
    return;
  }
  HomeDailyRecovery pending=home_daily_recovery;
  home_daily_recovery.active=false;
  if (!game_library_entry_recoverable(&pending.entry) ||
      !game_library_is_original_daily_on(&pending.entry,
          pending.year,pending.month,pending.day)) {
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  GameLibraryRecord current;
  StoreStatus primary=game_library_load(
      p->profile_directory,pending.entry.id,&current);
  if (primary!=(pending.entry.only_backup ? STORE_NOT_FOUND : STORE_CORRUPT)) {
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  GameLibraryRecord previous;
  if (game_library_load_previous(
          p->profile_directory,pending.entry.id,&previous)!=STORE_OK ||
      previous.revision!=pending.entry.revision ||
      previous.kind!=pending.entry.kind ||
      previous.result.status!=pending.entry.result.status ||
      previous.practice || !previous.original_daily ||
      !previous.result.is_daily || previous.result.practice ||
      previous.result.daily_year!=(uint16_t)pending.year ||
      previous.result.daily_month!=(uint8_t)pending.month ||
      previous.result.daily_day!=(uint8_t)pending.day) {
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  GameLibraryRecord recovered;
  if (game_library_recover_previous(
          p->profile_directory,pending.entry.id,&recovered)!=STORE_OK ||
      recovered.revision!=previous.revision ||
      recovered.kind!=previous.kind ||
      recovered.result.status!=previous.result.status ||
      !recovered.original_daily || recovered.practice ||
      recovered.result.daily_year!=(uint16_t)pending.year ||
      recovered.result.daily_month!=(uint8_t)pending.month ||
      recovered.result.daily_day!=(uint8_t)pending.day) {
    home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
    return;
  }
  if (recovered.result.status==SESSION_ACTIVE) {
    GameLibraryEntry entry=pending.entry;
    entry.revision=recovered.revision;
    if (journey_switch_offer(p,ui,gfx,false,JOURNEY_SWITCH_TODAY,&entry,pending.year,pending.month,pending.day)) return;
    if (journey_slot_needs_keep(&p->profile.daily) &&
        !game_attempt_id_equal(p->profile.daily.attempt_id,entry.id) &&
        journey_switch_offer(p,ui,gfx,true,JOURNEY_SWITCH_TODAY,&entry,pending.year,pending.month,pending.day)) return;
    (void)games_browser_resume_daily(p,game,ui,gfx,pending.entry.id,recovered.revision,
                                     pending.year,pending.month,pending.day);
  } else if (!games_browser_open_focused(
                 p,game,ui,gfx,pending.entry.id,true)) {
    home_daily_warning(game,ui,gfx,T_GAMES_UNAVAILABLE);
  }
}

static void home_daily_scan_pump(Persistence *p, Game *game,
                                 UI *ui, Gfx *gfx) {
  if (!home_daily_scan.active) return;
  bool finished=false;
  home_daily_scan.status=game_library_scan_step(
      &home_daily_scan.cursor,16u,home_daily_visit,&home_daily_scan,&finished);
  if (finished || home_daily_scan.status!=STORE_OK)
    home_daily_finish(p,game,ui,gfx);
}
/* The pre-scan checkpoint is separate from backup recovery and the
   checked post-scan retention retry. */
static void home_daily_begin_scan(Persistence *p, Game *game, UI *ui,
                                  Gfx *gfx) {
  if (!home_daily_intent_valid(p,ui)) {
    home_daily_intent.active=false;
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
    return;
  }
  int year=home_daily_intent.year;
  int month=home_daily_intent.month;
  int day=home_daily_intent.day;
  home_daily_intent.active=false;
  memset(&home_daily_scan,0,sizeof(home_daily_scan));
  home_daily_scan.year=year;home_daily_scan.month=month;home_daily_scan.day=day;
  home_daily_scan.status=game_library_scan_begin(
      p->profile_directory,&home_daily_scan.cursor);
  home_daily_scan.active=true;
  daily_lookup_scanning=true;
  if (home_daily_scan.status!=STORE_OK || home_daily_scan.cursor.finished)
    home_daily_finish(p,game,ui,gfx);
}

static bool home_daily_open_checkpoint(Persistence *p, UI *ui, Gfx *gfx) {
  AppModalRequest request={
      .kind=APP_MODAL_RECOVERY,.action=APP_MODAL_DAILY_CHECKPOINT,
      .binding=ui_modal_daily_binding(p,ui),
      .title=T_UNSAVED_TITLE,.body=T_DAILY_SAVE_RETRY_PROMPT,
      .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
  return ui_modal_open_request(gfx,ui,&request);
}

static void home_daily_checkpoint(Persistence *p, Game *game, UI *ui,
                                  Gfx *gfx, bool retry) {
  if (!home_daily_intent_valid(p,ui)) {
    home_daily_intent.active=false;
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
    return;
  }
  if (persistence_activation_blocked(p)) {
    home_daily_intent.active=false;
    home_daily_warning(game,ui,gfx,T_GAMES_ACTION_FAILED);
    return;
  }
  /* Preserve the verified Daily write and its post-rename idempotence.
     A failed retry owns only one SDL event, never a nested input loop. */
  bool saved=retry && (p->capture_failed || p->keep_pending_mask)
      ? persistence_retry_current(p,game,ui)
      : games_browser_daily_flush_verified(p);
  bool ready=saved && !p->capture_failed && !p->keep_pending_mask &&
             !save_policy_dirty(&p->save_policy);
  if (!home_daily_intent_valid(p,ui)) {
    home_daily_intent.active=false;
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
  } else if (ready) {
    home_daily_begin_scan(p,game,ui,gfx);
  } else {
    (void)home_daily_open_checkpoint(p,ui,gfx);
  }
}

static void home_daily_game(Persistence *p, Game *game, UI *ui, Gfx *gfx) {
  if (!p || !p->enabled || !game || !ui || !gfx || ui->screen!=SCR_TITLE)
    return;
  if (p->daily_activation_unresolved) {
    (void)games_daily_activation_offer(p,ui,gfx);
    return;
  }
  home_daily_recovery.active=false;
  home_daily_rollover.active=false;
  if (home_daily_scan.active) { home_daily_cancel(); return; }
  int year=0,month=0,day=0;
  if (!local_date(&year,&month,&day)) {
    home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);
    return;
  }
  const SessionState *saved=profile_slot_session(&p->profile.daily);
  HomeDailyIntent intent=home_daily_capture_intent(p,year,month,day);
  if (saved && session_can_continue_runtime(saved) &&
      !saved_daily_matches(p,year,month,day)) {
    AppModalRequest request={
        .kind=APP_MODAL_CONFIRM,.action=APP_MODAL_DAILY,
        .binding=ui_modal_daily_binding(p,ui),
        .title=T_DAILY_CHOOSE_TITLE,.body=T_DAILY_CHOOSE_PROMPT,
        .buttons={T_CANCEL,T_DAILY_OLDER,T_DAILY_TODAY},
        .button_count=3};
    if (ui_modal_open_request(gfx,ui,&request))
      home_daily_intent=intent;
    return;
  }
  home_daily_intent=intent;
  home_daily_checkpoint(p,game,ui,gfx,false);
}

static void home_daily_dispatch(Persistence *p, Game *game, UI *ui,
                                Gfx *gfx, const AppModalResult *choice) {
  if (!p || !game || !ui || !gfx || !choice ||
      choice->resolution!=APP_MODAL_CHOSEN ||
      (choice->action!=APP_MODAL_DAILY &&
       choice->action!=APP_MODAL_DAILY_CHECKPOINT))
    return;
  if (!app_modal_binding_equal(choice->binding,
        ui_modal_daily_binding(p,ui)) ||
      !home_daily_intent_valid(p,ui)) {
    home_daily_intent.active=false;
    return;
  }
  if (choice->action==APP_MODAL_DAILY && choice->button==1) {
    const SessionState *saved=profile_slot_session(&p->profile.daily);
    if (!saved || !session_can_continue_runtime(saved) ||
        !saved->is_daily ||
        saved->daily_year!=home_daily_intent.older_year ||
        saved->daily_month!=home_daily_intent.older_month ||
        saved->daily_day!=home_daily_intent.older_day ||
        saved_daily_matches(p,home_daily_intent.year,
                           home_daily_intent.month,home_daily_intent.day)) {
      home_daily_intent.active=false;
      home_daily_warning(game,ui,gfx,T_DAILY_READ_ERROR);
      return;
    }
    home_daily_intent.active=false;
    if (journey_switch_offer(p,ui,gfx,false,JOURNEY_SWITCH_OLDER,NULL,
          home_daily_intent.year,home_daily_intent.month,home_daily_intent.day)) return;
    victory_animation_reset();
    restore_saved_session(p,game,ui,true);
  } else if ((choice->action==APP_MODAL_DAILY && choice->button==2) ||
             (choice->action==APP_MODAL_DAILY_CHECKPOINT &&
              choice->button==1)) {
    home_daily_checkpoint(p,game,ui,gfx,
                          choice->action==APP_MODAL_DAILY_CHECKPOINT);
  }
}

static void journey_switch_dispatch(Persistence *p,Game *game,UI *ui,Gfx *gfx,
                                     const AppModalResult *choice) {
  if (choice->action!=APP_MODAL_JOURNEY_SWITCH) return;
  JourneySwitch pending=journey_switch;
  journey_switch.active=false;
  if (!pending.active || choice->resolution!=APP_MODAL_CHOSEN ||
      (choice->button!=1 && choice->button!=2) ||
      (pending.retry && choice->button!=1) ||
      !app_modal_binding_equal(choice->binding,pending.binding) ||
      !app_modal_binding_equal(choice->binding,ui_modal_current_binding(p,ui)) ||
      persistence_activation_blocked(p)) return;
  ProfileSlot *source=pending.source_daily?&p->profile.daily:&p->profile.normal;
  const ProfileSlot *dest=pending.target==JOURNEY_SWITCH_NEW?&p->profile.normal:&p->profile.daily;
  if (!source->present ||
      !game_attempt_id_equal(source->attempt_id,pending.source_id) ||
      source->revision!=pending.source_revision ||
      dest->present!=pending.target_present ||
      (dest->present && (!game_attempt_id_equal(dest->attempt_id,pending.target_id) ||
                        dest->revision!=pending.target_revision))) return;
  if (pending.target!=JOURNEY_SWITCH_NEW) {
    int y=0,m=0,d=0;
    if (!local_date(&y,&m,&d) || y!=pending.year || m!=pending.month || d!=pending.day) {
      home_daily_warning(game,ui,gfx,T_DAILY_DATE_CHANGED);return;
    }
  }
  if (game_attempt_id_valid(pending.archive_id)) {
    GameLibraryRecord record;
    if (game_library_load(p->profile_directory,pending.archive_id,&record)!=STORE_OK ||
        record.revision!=pending.archive_revision || record.kind!=GAME_RECORD_EXACT ||
        record.result.status!=SESSION_ACTIVE || !record.original_daily ||
        record.practice || !record.exact.session.is_daily ||
        record.exact.session.daily_year!=pending.year ||
        record.exact.session.daily_month!=pending.month ||
        record.exact.session.daily_day!=pending.day) return;
  }
  if (!pending.retry && !journey_slot_needs_keep(source)) return;
  bool saved=choice->button==1;
  bool ok=saved
      ? ((!pending.retry || persistence_retry_current(p,game,ui)) &&
         games_browser_save_departing(p,pending.source_daily))
      : journey_interrupt_slot(p,ui,pending.source_daily);
  if (!ok) {
    if (saved && source->present &&
        game_attempt_id_equal(source->attempt_id,pending.source_id)) {
      pending.retry=true;pending.source_revision=source->revision;
      if (source==dest) pending.target_revision=source->revision;
      journey_switch=pending;
      if (journey_switch_open(p,ui,gfx)) return;
    }
    (void)ui_modal_message(gfx,ui,T_STORAGE_ERROR,T_SAVE_FAILED);
    return;
  }
  if (pending.target==JOURNEY_SWITCH_NEW) {
    home_new_game(p,game,ui,gfx);
  } else if (pending.target==JOURNEY_SWITCH_OLDER) {
    victory_animation_reset();restore_saved_session(p,game,ui,true);
  } else {
    /* Rebind after the exact authorized write advances or clears the slot. */
    home_daily_intent=home_daily_capture_intent(p,pending.year,pending.month,pending.day);
    home_daily_checkpoint(p,game,ui,gfx,false);
  }
}

static void home_activate(Persistence *p, Game *game, UI *ui, Gfx *g,
                          bool *running) {
  ui_button_click();
  switch (home_focus) {
    case HOME_FOCUS_LANGUAGE:
      home_cycle_language(p, ui, 1);
      break;
    case HOME_FOCUS_MODE:
      home_cycle_mode(p, ui, 1);
      break;
    case HOME_FOCUS_DIFFICULTY:
      home_cycle_difficulty(p, ui, 1);
      break;
    case HOME_FOCUS_NEW:
      home_new_game(p, game, ui, g);
      break;
    case HOME_FOCUS_CONTINUE:
      if (ui->has_session) {
        victory_animation_reset();
        restore_saved_session(p, game, ui, journey_continue_daily(p));
      }
      break;
    case HOME_FOCUS_DAILY:
      home_daily_game(p, game, ui, g);
      break;
    case HOME_FOCUS_JOURNEY:
      if(games_browser_open(p,game,ui,g)) games_browser_change_view(p,g,JOURNEY_WON);
      break;
    case HOME_FOCUS_GAMES:
      (void)games_browser_open(p, game, ui, g);
      break;
    case HOME_FOCUS_HELP:
      info_keyboard_focus=INFO_FOCUS_BACK;
      (void)app_open_aux(ui, SCR_HELP);
      break;
    case HOME_FOCUS_ABOUT:
      info_keyboard_focus=INFO_FOCUS_BACK;
      (void)app_open_aux(ui, SCR_ABOUT);
      break;
    case HOME_FOCUS_SETTINGS:
      ui_settings_open(p, game, ui);
      break;
    case HOME_FOCUS_QUIT:
      if (request_exit(p, game, ui, g)) *running = false;
      break;
    default:
      break;
  }
}

static const char *about_url(int index) {
  static const char *const urls[2] = {
      "https://github.com/santirodriguez/Sudokura",
      "https://sudokura.cajapersonal.org/",
  };
  return index >= 0 && index < 2 ? urls[index] : NULL;
}

static void open_about_url(Gfx *g, const Game *game, UI *ui, int index) {
  const char *url = about_url(index);
  if (!url) return;
  ui_button_click();
  if (url_launcher_open(url) != URL_LAUNCH_OK) {
    (void)game;
    (void)ui_modal_message(g, ui, T_ABOUT, T_LINK_ERROR);
  }
}

static void info_focus_reset(void){info_keyboard_focus=INFO_FOCUS_BACK;help_scroll_reset();}
static void info_move_focus(const UI*ui,int direction){
  int count=ui&&ui->screen==SCR_ABOUT?INFO_FOCUS_COUNT:1;
  info_keyboard_focus=input_focus_step(info_keyboard_focus,count,direction);
}
static bool activate_info_focus(Persistence*p,const Game*game,UI*ui,Gfx*g){
  if(!ui||!g)return false;
  if(info_keyboard_focus==INFO_FOCUS_BACK){ui_button_click();return_from_info(p,game,ui);return true;}
  if(ui->screen!=SCR_ABOUT)return false;
  int link=info_keyboard_focus-INFO_FOCUS_LINK_0;
  if(link>=0&&link<2){open_about_url(g,game,ui,link);return true;}
  if(link==2){ui_open_url(ui_support_url(ui->language));return true;}
  if(link==3){ui_open_url(SUDOKURA_PRIVACY_POLICY_URL);return true;}
  return false;
}
static void activate_result_focus(Persistence*p,Game*game,UI*ui,Gfx*g){
  ui_button_click();victory_animation_reset();
  if(result_keyboard_focus==1){go_home_checked(p,game,ui,g);return;}
  if(ui->result==RES_WIN){new_game_requested(p,game,ui,g);}
  else restart_requested(p,game,ui,g);
}
static void activate_pause_focus(Persistence*p,const Game*game,UI*ui,Gfx*g){
  ui_button_click();
  if(pause_keyboard_focus==0){if(resume_user_pause(ui))(void)checkpoint_current_session(p,game,ui);}
  else go_home_checked(p,game,ui,g);
}
static bool activate_hint_focus(Persistence*p,Game*game,UI*ui){
  if(!hint_panel_interactive(ui))return false;
  if(hint_keyboard_focus==HINT_FOCUS_CANCEL){ui_button_click();clear_hint_preview(ui);return true;}
  if(hint_keyboard_focus==HINT_FOCUS_REVEAL){ui_button_click();(void)reveal_selected_cell(p,game,ui);return true;}
  ui_button_click();
  if(ui->hint_preview.status==HUMAN_HINT_LOGICAL)(void)apply_current_logic_hint(p,game,ui);
  else verify_current_entries(p,game,ui);
  return true;
}
static bool activate_play_focus(Persistence*p,Game*game,UI*ui,Gfx*g){
  if(!play_focus_enabled(game,ui,play_keyboard_focus))return false;
  switch(play_keyboard_focus){
    case PLAY_FOCUS_MENU:ui_button_click();go_home_checked(p,game,ui,g);return true;
    case PLAY_FOCUS_PAUSE:ui_button_click();pause_keyboard_focus=0;clock_pause(ui,PAUSE_MANUAL);(void)checkpoint_current_session(p,game,ui);return true;
    case PLAY_FOCUS_SAVE:ui_button_click();(void)games_browser_save_current(p,game,ui,g);return true;
    case PLAY_FOCUS_UNDO:
    case PLAY_FOCUS_REDO:{AppActionKind kind=play_keyboard_focus==PLAY_FOCUS_REDO?APP_ACTION_REDO:APP_ACTION_UNDO;ui_button_click();if(apply_history_action(game,ui,kind)){clear_hint_preview(ui);(void)stage_current_session(p,game,ui);}return true;}
    case PLAY_FOCUS_RESTART:ui_button_click();restart_requested(p,game,ui,g);return true;
    case PLAY_FOCUS_CLEAR:ui_button_click();if(clear_selected_available(game,ui)&&apply_player_input(game,ui,ui->sel_r,ui->sel_c,0,false)){clear_hint_preview(ui);(void)stage_current_session(p,game,ui);}return true;
    case PLAY_FOCUS_HINT:ui_button_click();(void)prepare_hint_preview(game,ui);if(ui->hint_preview_active)hint_focus_reset(ui);return true;
    case PLAY_FOCUS_NOTES:ui_button_click();ui->notes_mode=!ui->notes_mode;show_toast(ui,tr(ui->language,ui->notes_mode?T_NOTES_ON:T_NOTES_OFF));(void)stage_current_session(p,game,ui);return true;
    case PLAY_FOCUS_VERIFY:ui_button_click();verify_current_entries(p,game,ui);return true;
    case PLAY_FOCUS_SETTINGS:ui_button_click();ui_settings_open(p,game,ui);return true;
    case PLAY_FOCUS_HELP:ui_button_click();info_focus_reset();open_info_from_play(p,game,ui,SCR_HELP);return true;
    case PLAY_FOCUS_MORE:ui_button_click();ui_more_open_panel(ui);return true;
    case PLAY_FOCUS_STRICT:ui_button_click();ui->strict_mode=!ui->strict_mode;show_toast(ui,tr(ui->language,ui->strict_mode?T_STRICT:T_FREE));(void)save_preferences(p,ui);(void)stage_current_session(p,game,ui);return true;
    case PLAY_FOCUS_SAVE_RETRY:ui_button_click();(void)persistence_retry_current(p,game,ui);return true;
    default:
      if(play_keyboard_focus>=PLAY_FOCUS_NUMBER_1){int number=play_keyboard_focus-PLAY_FOCUS_NUMBER_1+1;if(apply_player_input(game,ui,ui->sel_r,ui->sel_c,number,ui->notes_mode)){clear_hint_preview(ui);(void)stage_current_session(p,game,ui);if(ui_touch_replayed)ui_android_haptic();}return true;}
      return false;
  }
}

static bool ui_more_activate_action(Persistence *p, Game *game, UI *ui,
                                    Gfx *gfx, int action) {
  if (!ui || !ui_more_open || action < 0 || action >= GEOMETRY_MORE_COUNT)
    return false;
  ui_more_close(ui);
  if (action == MORE_ABOUT) {
    ui_button_click();
    info_focus_reset();
    open_info_from_play(p,game,ui,SCR_ABOUT);
    return true;
  }
  const int focuses[GEOMETRY_MORE_COUNT] = {
    PLAY_FOCUS_RESTART,PLAY_FOCUS_HINT,PLAY_FOCUS_VERIFY,
    PLAY_FOCUS_SETTINGS,PLAY_FOCUS_HELP,PLAY_FOCUS_MORE
  };
  int focus=focuses[action];
  /* The compact More panel intentionally exposes otherwise hidden actions. */
  play_keyboard_focus=focus;
  switch (action) {
    case MORE_RESTART:
      ui_button_click();
      restart_requested(p,game,ui,gfx);
      break;
    case MORE_HINT:
      ui_button_click();
      (void)prepare_hint_preview(game,ui);
      if (ui->hint_preview_active) hint_focus_reset(ui);
      break;
    case MORE_VERIFY:
      ui_button_click();
      verify_current_entries(p,game,ui);
      break;
    case MORE_SETTINGS:
      ui_button_click();
      ui_settings_open(p,game,ui);
      break;
    case MORE_HELP:
      ui_button_click();
      info_focus_reset();
      open_info_from_play(p,game,ui,SCR_HELP);
      break;
    default: return false;
  }
  play_keyboard_focus=PLAY_FOCUS_MORE;
  return true;
}

static bool open_global_info_key(Persistence *persistence, const Game *game,
                                 UI *ui, SDL_Keycode key) {
  InputInfoShortcut shortcut = input_info_shortcut(key);
  if (shortcut == INPUT_INFO_NONE) return false;
  Screen target =
      shortcut == INPUT_INFO_HELP ? SCR_HELP : SCR_ABOUT;

  ui_button_click();
  info_focus_reset();
  if (ui->screen == target) return true;
  if (ui->screen == SCR_PLAY)
    open_info_from_play(persistence, game, ui, target);
  else
    (void)app_open_aux(ui, target);
  return true;
}

static bool settle_terminal(Persistence *persistence, Game *game, UI *ui) {
  if (!ui || ui->screen != SCR_PLAY || ui->result != RES_NONE ||
      ui->pause_reasons != 0)
    return false;
  uint64_t decision_ms = now_ms();
  AppActionOutcome outcome =
      app_check_terminal(game, ui, app_clock_elapsed_s(ui, decision_ms));
  if (!outcome.terminal) return false;
  finish_terminal_action(ui, decision_ms);
  result_keyboard_focus=0;
  (void)checkpoint_current_session(persistence, game, ui);
  return true;
}

static TextKey persistence_startup_error_key(const Persistence *p) {
  if (!p) return T_PROFILE_IO_ERROR;
  if (p->lock_status==STORE_LOCK_BUSY) return T_PROFILE_IN_USE;
  if (p->lock_status!=STORE_LOCK_ACQUIRED) return T_PROFILE_IO_ERROR;
  if (p->profile_status==STORE_CORRUPT) return T_PROFILE_CORRUPT;
  if (p->profile_status==STORE_INCOMPATIBLE) return T_PROFILE_INCOMPATIBLE;
  if (p->profile_status!=STORE_OK) return T_PROFILE_IO_ERROR;
  return T_COUNT;
}

#if !defined(__ANDROID__)
static bool saved_window_display(const Preferences *preferences,
                                 int *display_index,
                                 SDL_Rect *usable_out) {
  if (!preferences || preferences->window_x == INT32_MIN ||
      preferences->window_y == INT32_MIN)
    return false;
  int count = SDL_GetNumVideoDisplays();
  for (int i = 0; i < count; ++i) {
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(i, &usable) != 0) continue;
    int probe_w=(int)preferences->window_width;
    int probe_h=(int)preferences->window_height;
    if(probe_w>usable.w)probe_w=usable.w;
    if(probe_h>usable.h)probe_h=usable.h;
    DesktopRect saved = {
        preferences->window_x, preferences->window_y, probe_w, probe_h};
    DesktopRect display = {usable.x, usable.y, usable.w, usable.h};
    if (desktop_rect_has_visible_area(saved, display, 64)) {
      if (display_index) *display_index = i;
      if (usable_out) *usable_out = usable;
      return true;
    }
  }
  return false;
}
#endif

static void apply_window_preferences(Gfx *g, const Preferences *preferences,
                                     UI *ui) {
#if defined(__ANDROID__)
  (void)g; (void)preferences; (void)ui;
  /* Host SurfaceView owns its own dimensions. */
  return;
#else
  if (!g || !g->win || !preferences || !ui) return;
  int display = 0;
  SDL_Rect usable = {0, 0, 0, 0};
  bool saved_visible = saved_window_display(preferences, &display, &usable);
  if (!saved_visible && SDL_GetDisplayUsableBounds(display, &usable) != 0)
    usable = (SDL_Rect){0, 0, 1920, 1080};

  int width = (int)preferences->window_width;
  int height = (int)preferences->window_height;
  (void)geometry_normalize_window_size(width, height, &width, &height);
  if (usable.w > 0 && width > usable.w) width = usable.w;
  if (usable.h > 0 && height > usable.h) height = usable.h;
  (void)geometry_normalize_window_size(width, height, &width, &height);
  SDL_SetWindowSize(g->win, width, height);

  if (saved_visible) {
    SDL_SetWindowPosition(g->win, preferences->window_x,
                         preferences->window_y);
  } else {
    SDL_SetWindowPosition(g->win, SDL_WINDOWPOS_CENTERED_DISPLAY(display),
                          SDL_WINDOWPOS_CENTERED_DISPLAY(display));
  }
  SDL_PumpEvents();
  if (!app_refresh_renderer_metrics(g, ui))
    fprintf(stderr, "restored window metrics unavailable: %s\n",
            SDL_GetError());
  else
    gfx_capture_restored_bounds(g);
  if (preferences->window_maximized) {
    SDL_MaximizeWindow(g->win);
    SDL_PumpEvents();
    if (!app_refresh_renderer_metrics(g, ui))
      fprintf(stderr, "maximized window metrics unavailable: %s\n",
              SDL_GetError());
  }
#endif
}

static void capture_window_preferences(Persistence *p, Gfx *g, UI *ui) {
  if (!p || !p->enabled || !g || !g->win || !ui) return;
#if defined(__ANDROID__)
  return; /* Android resizing does not rewrite preferences. */
#endif
  gfx_capture_restored_bounds(g);
  Uint32 flags = SDL_GetWindowFlags(g->win);
  if (g->restored_bounds_valid) {
    p->preferences.window_x = g->restored_x;
    p->preferences.window_y = g->restored_y;
    p->preferences.window_width = (uint32_t)g->restored_width;
    p->preferences.window_height = (uint32_t)g->restored_height;
  }
  p->preferences.window_maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
  (void)save_preferences(p, ui);
}

static bool request_exit(Persistence *p, const Game *game, UI *ui, Gfx *g) {
  if (!p || !ui || !g) return true;
  if (ui_modal.active || ui_modal_has_pending()) return false;
  if (ui->session_open && game && !stage_current_session(p, game, ui)) {
    /* Keep the live attempt available for Retry after any capture failure.
       Never offer Abandon while its current checkpoint is unresolved. */
    (void)ui_modal_open_exit(p, ui, g);
    return false;
  }
  if (ui->session_open && ui->screen == SCR_PLAY &&
      ui->result == RES_NONE && ui->attempt_started) {
    /* An unavailable confirmation must not authorize leaving the attempt. */
    (void)journey_leave_prompt(p, ui, g, true);
    return false;
  }
  capture_window_preferences(p, g, ui);
  if (p->save_policy.dirty_mask == 0 ||
      persistence_retry_current(p, game, ui))
    return true;
  /* A failed save must never spin inside SDL_ShowMessageBox or discard state.
     The main pump owns the Retry/Discard/Back continuation. */
  (void)ui_modal_open_exit(p, ui, g);
  return false;
}

/* When no renderer exists, a normal Exit modal would be invisible. Only
   leave after the established durable save gate confirms safe persistence. */
static bool renderer_unavailable_safe_exit(Persistence *p, const Game *game,
                                            UI *ui, Gfx *gfx) {
  if (!p || !ui || !gfx) return false;
  if (ui->session_open && game &&
      !stage_current_session(p, game, ui)) {
    renderer_recovery_save_failed = true;
    return false;
  }
  capture_window_preferences(p, gfx, ui);
  if (p->save_policy.dirty_mask == 0 ||
      persistence_retry_current(p, game, ui))
    return true;
  fprintf(stderr, "renderer unavailable: exit deferred; unsaved data retained\n");
  renderer_recovery_save_failed = true;
  return false;
}

static void renderer_recovery_dispatch(Persistence *p, const Game *game,
                                      UI *ui, Gfx *gfx, bool *running,
                                      int *exit_status) {
  int command = SDL_AtomicSet(&renderer_recovery_command, 0);
  if (!command || command / 2 != SDL_AtomicGet(&renderer_recovery_token) ||
      app_suspended || gfx->renderer_ready) return;
  SDL_AtomicSet(&renderer_recovery_token, 0);
  if ((command & 1) == 0) {
    (void)app_restore_renderer_resources(gfx, ui);
  } else if (startup_recovery_active || startup_loading_active) {
    *running = false;
    *exit_status = 1;
  } else if (renderer_unavailable_safe_exit(p, game, ui, gfx)) {
    *running = false;
  } else {
    renderer_recovery_save_failed = true;
  }
  renderer_recovery_sync(*running ? gfx : NULL, ui, true);
}

static double wall_clock_ms(void){
  Uint64 frequency=SDL_GetPerformanceFrequency();
  if(frequency==0)return 0.0;
  Uint64 counter=SDL_GetPerformanceCounter();
  return (double)counter*1000.0/(double)frequency;
}

static void sort_doubles(double*values,int count){
  for(int i=1;i<count;i++){
    double value=values[i];int j=i-1;
    while(j>=0&&values[j]>value){values[j+1]=values[j];j--;}
    values[j+1]=value;
  }
}

static long desktop_benchmark_rss_kb(void){
#if defined(__linux__)
  FILE*f=fopen("/proc/self/statm","r");
  if(!f)return -1;
  long total=0,resident=0;
  int ok=fscanf(f,"%ld %ld",&total,&resident);
  fclose(f);
  if(ok!=2)return -1;
  long page=sysconf(_SC_PAGESIZE);
  if(page<=0)return -1;
  return resident*(page/1024);
#else
  return -1;
#endif
}

static int desktop_wait_timeout_ms(const Gfx*g,const UI*ui){
  if(!g||!ui||!g->renderer_ready)return 250;
  if(victory_animation_active||ui->toast_on)return g->software_renderer?34:16;
  if(ui->screen==SCR_PLAY&&ui->session_open&&ui->result==RES_NONE&&
     !app_pause_hides_play(ui)&&!ui->reduced_motion)
    return g->software_renderer?34:16;
  if(ui->screen==SCR_PLAY&&ui->session_open&&ui->result==RES_NONE&&
     ui->pause_reasons==0)
    return 250;
  return 250;
}

static bool desktop_dynamic_frame_due(const UI*ui){
  if(!ui)return false;
  if(victory_animation_active||ui->toast_on)return true;
  if(ui->screen==SCR_PLAY&&ui->session_open&&ui->result==RES_NONE&&
     !app_pause_hides_play(ui)&&!ui->reduced_motion)
    return true;
  if(ui->screen==SCR_PLAY&&ui->session_open&&ui->result==RES_NONE&&
     ui->pause_reasons==0)
    return true;
  return false;
}

static int benchmark_editable_cell(const Game*game){
  if(!game)return -1;
  for(int i=0;i<81;i++)if(!game->fixed[i])return i;
  return -1;
}

static int run_desktop_benchmark(Gfx*g,Game*game,UI*ui,double process_start_ms){
  if(!g||!game||!ui)return 1;
  ui->screen=SCR_TITLE;ui->prev_screen=SCR_TITLE;ui->reduced_motion=true;
  app_frame(g,game,ui);
  double startup_ms=wall_clock_ms()-process_start_ms;

  const GameDifficulty difficulties[3]={
      DIFFICULTY_EASY,DIFFICULTY_MEDIUM,DIFFICULTY_HARD};
  const uint64_t seed_base[3]={
      UINT64_C(0x60010001),UINT64_C(0x60020002),UINT64_C(0x60030003)};
  double generation_samples[3][5];
  double generation_p50[3]={0,0,0};
  double generation_max[3]={0,0,0};
  Game benchmark_game;
  memset(&benchmark_game,0,sizeof(benchmark_game));
  for(int difficulty=0;difficulty<3;difficulty++){
    for(int sample=0;sample<5;sample++){
      Game generated;
      uint64_t seed=seed_base[difficulty]+(uint64_t)sample*UINT64_C(0x101);
      double start=wall_clock_ms();
      if(!game_new_difficulty_revision(&generated,seed,difficulties[difficulty],
                                       SUDOKURA_GENERATOR_REVISION)){
        fprintf(stderr,"desktop benchmark generation failed at %d/%d\n",
                difficulty,sample);
        return 1;
      }
      generation_samples[difficulty][sample]=wall_clock_ms()-start;
      if(difficulty==1&&sample==2)benchmark_game=generated;
    }
    sort_doubles(generation_samples[difficulty],5);
    generation_p50[difficulty]=generation_samples[difficulty][2];
    generation_max[difficulty]=generation_samples[difficulty][4];
  }

  *game=benchmark_game;
  ui->mode=MODE_CLASSIC;ui->strict_mode=false;ui->sel_r=4;ui->sel_c=4;
  ui->is_daily=false;ui->result=RES_NONE;ui->pause_reasons=0;
  begin_fresh_play(ui);ui->reduced_motion=true;
  int cell=benchmark_editable_cell(game);
  if(cell<0)return 1;
  ui->sel_r=cell/9;ui->sel_c=cell%9;
  app_frame(g,game,ui);

  double input_samples[31];
  for(int i=0;i<31;i++){
    GameEdit edit;
    int value=game->solution[cell];
    double start=wall_clock_ms();
    GameInputResult result=game_apply_input_recorded(
        game,cell/9,cell%9,value,false,false,false,&edit);
    if(result!=GAME_INPUT_CORRECT)return 1;
    app_frame(g,game,ui);
    input_samples[i]=wall_clock_ms()-start;
    if(!game_apply_edit(game,&edit,false))return 1;
  }
  sort_doubles(input_samples,31);

  ProfileData profile;
  profile_defaults(&profile);
  SessionState session;
  memset(&session,0,sizeof(session));
  session.game=*game;session.mode=MODE_CLASSIC;
  session.selected_row=ui->sel_r;session.selected_column=ui->sel_c;
  session.status=SESSION_ACTIVE;session.elapsed_ms=UINT64_C(123456);
  if(!profile_slot_set_runtime(&profile.normal,&session,false))return 1;
  const char*save_path=".sudokura-desktop-benchmark.dat";
  const char*backup_path=".sudokura-desktop-benchmark.dat.bak";
  (void)store_remove_file(save_path);(void)store_remove_file(backup_path);
  double save_samples[7];
  for(int i=0;i<7;i++){
    double start=wall_clock_ms();
    if(profile_save_runtime_file(save_path,backup_path,&profile)!=STORE_OK)
      return 1;
    save_samples[i]=wall_clock_ms()-start;
  }
  sort_doubles(save_samples,7);
  (void)store_remove_file(save_path);(void)store_remove_file(backup_path);

  /* Phase 8.R2: measure complete user-visible action paths before optimizing.
     These fixtures stay local to --desktop-benchmark and never touch the user
     profile. "event" starts immediately before the semantic action call; the
     final sample ends after SDL_RenderPresent through app_frame(). */
  enum { LATENCY_SAMPLES=9 };
  double menu_action_samples[LATENCY_SAMPLES],menu_present_samples[LATENCY_SAMPLES];
  double continue_action_samples[LATENCY_SAMPLES],continue_present_samples[LATENCY_SAMPLES];
  double continue_validate_samples[LATENCY_SAMPLES];
  double verify_action_samples[LATENCY_SAMPLES],verify_present_samples[LATENCY_SAMPLES];
  double verify_logic_samples[LATENCY_SAMPLES];
  double new_action_samples[LATENCY_SAMPLES],new_present_samples[LATENCY_SAMPLES];
  double new_feedback_samples[LATENCY_SAMPLES];

  Persistence latency_p;
  memset(&latency_p,0,sizeof(latency_p));
  latency_p.enabled=true;
  profile_defaults(&latency_p.profile);
  latency_p.preferences=latency_p.profile.preferences;
  latency_p.preferences.mode=MODE_CLASSIC;
  latency_p.preferences.difficulty=DIFFICULTY_MEDIUM;
  latency_p.profile.preferences=latency_p.preferences;
  save_policy_init(&latency_p.save_policy);
  snprintf(latency_p.profile_path,sizeof(latency_p.profile_path),
           ".sudokura-latency-profile.dat");
  snprintf(latency_p.profile_backup_path,sizeof(latency_p.profile_backup_path),
           ".sudokura-latency-profile.dat.bak");
  (void)store_remove_file(latency_p.profile_path);
  (void)store_remove_file(latency_p.profile_backup_path);

  SessionState latency_session;
  memset(&latency_session,0,sizeof(latency_session));
  latency_session.game=benchmark_game;
  latency_session.mode=MODE_CLASSIC;
  latency_session.selected_row=4;
  latency_session.selected_column=4;
  latency_session.status=SESSION_ACTIVE;
  latency_session.elapsed_ms=UINT64_C(123456);
  if(!profile_slot_set(&latency_p.profile.normal,&latency_session,false))return 1;
  latency_p.saved=latency_session;
  latency_p.profile.preferences=latency_p.preferences;

  for(int i=0;i<LATENCY_SAMPLES;i++){
    Game action_game=benchmark_game;
    UI action_ui;
    app_state_init(&action_ui);
    action_ui.mode=MODE_CLASSIC;
    action_ui.reduced_motion=true;
    action_ui.sel_r=4;action_ui.sel_c=4;
    begin_fresh_play(&action_ui);
    latency_p.profile.normal.present=true;
    latency_p.profile.normal.value.session=latency_session;
    latency_p.profile.normal.value.assisted=false;
    latency_p.saved=latency_session;
    save_policy_init(&latency_p.save_policy);

    double event_start=wall_clock_ms();
    go_home_base(&latency_p,&action_game,&action_ui,false);
    double action_done=wall_clock_ms();
    app_frame(g,&action_game,&action_ui);
    double present_done=wall_clock_ms();
    menu_action_samples[i]=action_done-event_start;
    menu_present_samples[i]=present_done-event_start;
  }

  for(int i=0;i<LATENCY_SAMPLES;i++){
    Game action_game=benchmark_game;
    UI action_ui;
    app_state_init(&action_ui);
    action_ui.screen=SCR_TITLE;
    action_ui.prev_screen=SCR_TITLE;
    action_ui.reduced_motion=true;
    latency_p.profile.normal.present=true;
    latency_p.profile.normal.value.session=latency_session;
    latency_p.profile.normal.value.assisted=false;
    latency_p.saved=latency_session;
    save_policy_init(&latency_p.save_policy);

    double validate_start=wall_clock_ms();
    if(!session_validate(&latency_p.profile.normal.value.session))return 1;
    continue_validate_samples[i]=wall_clock_ms()-validate_start;

    double event_start=wall_clock_ms();
    restore_saved_session(&latency_p,&action_game,&action_ui,false);
    double action_done=wall_clock_ms();
    app_frame(g,&action_game,&action_ui);
    double present_done=wall_clock_ms();
    continue_action_samples[i]=action_done-event_start;
    continue_present_samples[i]=present_done-event_start;
  }

  for(int i=0;i<LATENCY_SAMPLES;i++){
    Game logic_game=benchmark_game;
    UI logic_ui;
    app_state_init(&logic_ui);
    logic_ui.mode=MODE_CLASSIC;
    logic_ui.reduced_motion=true;
    logic_ui.sel_r=4;logic_ui.sel_c=4;
    begin_fresh_play(&logic_ui);
    double logic_start=wall_clock_ms();
    (void)apply_verify_action(&logic_game,&logic_ui);
    verify_logic_samples[i]=wall_clock_ms()-logic_start;

    Game action_game=benchmark_game;
    UI action_ui;
    app_state_init(&action_ui);
    action_ui.mode=MODE_CLASSIC;
    action_ui.reduced_motion=true;
    action_ui.sel_r=4;action_ui.sel_c=4;
    begin_fresh_play(&action_ui);
    latency_p.profile.normal.present=true;
    latency_p.profile.normal.value.session=latency_session;
    latency_p.profile.normal.value.assisted=false;
    latency_p.saved=latency_session;
    save_policy_init(&latency_p.save_policy);

    double event_start=wall_clock_ms();
    verify_current_entries(&latency_p,&action_game,&action_ui);
    double action_done=wall_clock_ms();
    app_frame(g,&action_game,&action_ui);
    double present_done=wall_clock_ms();
    verify_action_samples[i]=action_done-event_start;
    verify_present_samples[i]=present_done-event_start;
  }

  for(int i=0;i<LATENCY_SAMPLES;i++){
    Game feedback_game=benchmark_game;
    UI feedback_ui;
    app_state_init(&feedback_ui);
    feedback_ui.screen=SCR_TITLE;
    feedback_ui.reduced_motion=true;
    feedback_ui.generating=true;
    feedback_ui.generation_attempt=1;
    feedback_ui.generation_max_attempts=
        game_generation_attempt_budget(DIFFICULTY_MEDIUM);
    double feedback_start=wall_clock_ms();
    app_frame(g,&feedback_game,&feedback_ui);
    new_feedback_samples[i]=wall_clock_ms()-feedback_start;

    Game action_game;
    memset(&action_game,0,sizeof(action_game));
    UI action_ui;
    app_state_init(&action_ui);
    action_ui.screen=SCR_TITLE;
    action_ui.reduced_motion=true;
    latency_p.preferences.mode=MODE_CLASSIC;
    latency_p.preferences.difficulty=DIFFICULTY_MEDIUM;
    latency_p.profile.preferences=latency_p.preferences;
    memset(&latency_p.profile.normal,0,sizeof(latency_p.profile.normal));
    memset(&latency_p.saved,0,sizeof(latency_p.saved));
    save_policy_init(&latency_p.save_policy);

    double event_start=wall_clock_ms();
    GameGenerationResult generated=
        start_new_session_base(&latency_p,&action_game,&action_ui,NULL);
    if(generated!=GAME_GENERATION_OK)return 1;
    double action_done=wall_clock_ms();
    app_frame(g,&action_game,&action_ui);
    double present_done=wall_clock_ms();
    new_action_samples[i]=action_done-event_start;
    new_present_samples[i]=present_done-event_start;
  }

  sort_doubles(menu_action_samples,LATENCY_SAMPLES);
  sort_doubles(menu_present_samples,LATENCY_SAMPLES);
  sort_doubles(continue_action_samples,LATENCY_SAMPLES);
  sort_doubles(continue_present_samples,LATENCY_SAMPLES);
  sort_doubles(continue_validate_samples,LATENCY_SAMPLES);
  sort_doubles(verify_action_samples,LATENCY_SAMPLES);
  sort_doubles(verify_present_samples,LATENCY_SAMPLES);
  sort_doubles(verify_logic_samples,LATENCY_SAMPLES);
  sort_doubles(new_action_samples,LATENCY_SAMPLES);
  sort_doubles(new_present_samples,LATENCY_SAMPLES);
  sort_doubles(new_feedback_samples,LATENCY_SAMPLES);
  (void)store_remove_file(latency_p.profile_path);
  (void)store_remove_file(latency_p.profile_backup_path);

  ui->screen=SCR_TITLE;ui->session_open=false;g->dirty=true;app_frame(g,game,ui);
  clock_t cpu_start=clock();double idle_start=wall_clock_ms();
  while(wall_clock_ms()-idle_start<1000.0){
    SDL_Event event;
    int timeout=desktop_wait_timeout_ms(g,ui);
    double remaining=1000.0-(wall_clock_ms()-idle_start);
    if(remaining<timeout)timeout=(int)remaining;
    if(timeout<1)timeout=1;
    if(SDL_WaitEventTimeout(&event,timeout)){
      while(SDL_PollEvent(&event)){}
    }
    app_tick(g,game,ui);
  }
  double idle_wall=wall_clock_ms()-idle_start;
  double idle_cpu_ms=(double)(clock()-cpu_start)*1000.0/CLOCKS_PER_SEC;
  double idle_cpu_percent=idle_wall>0.0?idle_cpu_ms*100.0/idle_wall:0.0;

  long rss_before=desktop_benchmark_rss_kb();
  long rss_after_warmup=-1,rss_after_repeat=-1;
  const int sizes[][2]={{640,480},{1024,768},{1366,768},{360,640}};
  for(int pass=0;pass<2;pass++){
    for(int i=0;i<48;i++){
      ui->language=(Language)(i%LANG_COUNT);ui->dark_theme=(i&1)!=0;
      SDL_SetWindowSize(g->win,sizes[i%4][0],sizes[i%4][1]);
      SDL_PumpEvents();
      apply_window_resize(g,sizes[i%4][0],sizes[i%4][1]);
      SDL_Event discarded;
      while(SDL_PollEvent(&discarded)){}
      app_frame(g,game,ui);
    }
    if(pass==0)rss_after_warmup=desktop_benchmark_rss_kb();
    else rss_after_repeat=desktop_benchmark_rss_kb();
  }

  printf("desktop_benchmark_version=3\n");
  printf("startup_first_home_ms=%.3f\n",startup_ms);
  printf("menu_action_p50_ms=%.3f\n",menu_action_samples[LATENCY_SAMPLES/2]);
  printf("menu_event_to_present_p50_ms=%.3f\n",menu_present_samples[LATENCY_SAMPLES/2]);
  printf("continue_validate_p50_ms=%.3f\n",continue_validate_samples[LATENCY_SAMPLES/2]);
  printf("continue_action_p50_ms=%.3f\n",continue_action_samples[LATENCY_SAMPLES/2]);
  printf("continue_event_to_present_p50_ms=%.3f\n",continue_present_samples[LATENCY_SAMPLES/2]);
  printf("verify_logic_p50_ms=%.3f\n",verify_logic_samples[LATENCY_SAMPLES/2]);
  printf("verify_action_p50_ms=%.3f\n",verify_action_samples[LATENCY_SAMPLES/2]);
  printf("verify_event_to_present_p50_ms=%.3f\n",verify_present_samples[LATENCY_SAMPLES/2]);
  printf("new_game_feedback_present_p50_ms=%.3f\n",new_feedback_samples[LATENCY_SAMPLES/2]);
  printf("new_game_action_p50_ms=%.3f\n",new_action_samples[LATENCY_SAMPLES/2]);
  printf("new_game_event_to_present_p50_ms=%.3f\n",new_present_samples[LATENCY_SAMPLES/2]);
  printf("input_render_p50_ms=%.3f\n",input_samples[15]);
  printf("idle_cpu_percent=%.3f\n",idle_cpu_percent);
  printf("generation_easy_p50_ms=%.3f\n",generation_p50[0]);
  printf("generation_easy_max_ms=%.3f\n",generation_max[0]);
  printf("generation_medium_p50_ms=%.3f\n",generation_p50[1]);
  printf("generation_medium_max_ms=%.3f\n",generation_max[1]);
  printf("generation_hard_p50_ms=%.3f\n",generation_p50[2]);
  printf("generation_hard_max_ms=%.3f\n",generation_max[2]);
  printf("save_p50_ms=%.3f\n",save_samples[3]);
  printf("rss_before_kb=%ld\n",rss_before);
  printf("rss_after_warmup_kb=%ld\n",rss_after_warmup);
  printf("rss_after_repeat_kb=%ld\n",rss_after_repeat);
  printf("rss_repeat_delta_kb=%ld\n",
         rss_after_warmup>=0&&rss_after_repeat>=0
             ?rss_after_repeat-rss_after_warmup:-1L);
  printf("text_cache_entries=%d\n",text_cache_entry_count());
  printf("text_cache_capacity=%d\n",TEXT_CACHE_CAPACITY);
  printf("renderer=%s\n",g->software_renderer?"software":"accelerated");
  printf("scale_milli=%d\n",g->metrics.scale_milli);
  return 0;
}

static void app_render_startup_splash(Gfx *gfx, Language language) {
  if (!gfx || !gfx->ren || !gfx->renderer_ready || app_suspended) return;
  SDL_SetRenderDrawColor(gfx->ren,16,19,30,255);
  SDL_RenderClear(gfx->ren);
  int width=gfx->width<640?gfx->width-36:520;
  if(width<120)width=120;
  SDL_Rect logo={(gfx->width-width)/2,gfx->height/2-103,width,90};
  draw_wordmark(gfx,logo);
  SDL_Rect message={(gfx->width-width)/2,gfx->height/2+18,width,52};
  (void)draw_fitted_text(gfx,tr(language,T_STARTUP_LOADING),
                         (SDL_Color){200,214,245,255},
                         message,19,10);
  SDL_RenderPresent(gfx->ren);
  gfx->dirty=true;
}

/* Exercise the actual SDL routing gate, including headless capture failure. */
/* Keep platform-specific smoke failures actionable even in packaged GUI builds. */
#define UI_SMOKE_FAIL() do { \
  fprintf(stderr,"pointer smoke failed at %s:%d\\n",__FILE__,__LINE__); \
  goto done; \
} while (0)
static bool ui_pointer_smoke_check(Gfx *gfx, UI *ui) {
  UI saved_ui = *ui;
  GamesBrowser saved_browser = games_browser;
  const Gfx *saved_browser_window = games_browser_window;
  bool saved_settings = settings_open, saved_popup = audio_control_popup_open;
  bool saved_more = ui_more_open, saved_more_owner = ui_more_modal_owned;
  int saved_more_focus = ui_more_focus;
  bool passed = false;
  SDL_Event event; SDL_zero(event);
  settings_open = false;
  audio_control_popup_open = false;
  ui->screen = SCR_TITLE;
  ui->pause_reasons = 0;
  ui->generating = false;
  ui->hint_preview_active = false;
  ui->has_session = true;
  AppGeometry geo;
  if (!get_geometry(gfx, ui, &geo)) UI_SMOKE_FAIL();
  SDL_Rect first = sdl_rect(geo.home_primary[0]);
  SDL_Rect second = sdl_rect(geo.home_primary[1]);
#define PRESS_AT(rect) do { \
  SDL_zero(event); event.type = SDL_MOUSEBUTTONDOWN; \
  event.button.button = SDL_BUTTON_LEFT; \
  event.button.x = (rect).x + (rect).w / 2; \
  event.button.y = (rect).y + (rect).h / 2; \
  if (ui_pointer_prepare(&event) || !ui_pointer_capture.active) UI_SMOKE_FAIL(); \
} while (0)
#define RELEASE_OK(expected) do { \
  event.type = SDL_MOUSEBUTTONUP; \
  if (ui_pointer_prepare(&event) != (expected) || ui_pointer_capture.active) UI_SMOKE_FAIL(); \
} while (0)
  PRESS_AT(first);
  RELEASE_OK(true);
  RELEASE_OK(false);
  PRESS_AT(first);
  event.button.x = second.x + second.w / 2;
  event.button.y = second.y + second.h / 2;
  RELEASE_OK(false);
  PRESS_AT(first);
  SDL_Event motion; SDL_zero(motion);
  motion.type = SDL_MOUSEMOTION;
  motion.motion.state = SDL_BUTTON_LMASK;
  motion.motion.x = -10; motion.motion.y = -10;
  (void)ui_pointer_prepare(&motion);
  if (ui_pointer_capture.inside) UI_SMOKE_FAIL();
  motion.motion.x = event.button.x; motion.motion.y = event.button.y;
  (void)ui_pointer_prepare(&motion);
  if (!ui_pointer_capture.inside) UI_SMOKE_FAIL();
  RELEASE_OK(true);
  const Uint8 cancellations[] = {SDL_WINDOWEVENT_FOCUS_LOST,
      SDL_WINDOWEVENT_HIDDEN, SDL_WINDOWEVENT_MINIMIZED,
      SDL_WINDOWEVENT_SIZE_CHANGED, SDL_WINDOWEVENT_LEAVE};
  for (size_t i = 0; i < sizeof(cancellations); ++i) {
    PRESS_AT(first);
    SDL_Event window; SDL_zero(window);
    window.type = SDL_WINDOWEVENT; window.window.event = cancellations[i];
    (void)ui_pointer_prepare(&window);
    RELEASE_OK(false);
  }
  PRESS_AT(first);
  ui->screen = SCR_HELP;
  RELEASE_OK(false);
  ui->screen = SCR_TITLE;
  PRESS_AT(first);
  settings_open = true;
  RELEASE_OK(false);
  settings_open = false;
  ui->screen = SCR_PLAY;
  ui->session_open = true;
  ui->result = RES_NONE;
  ui->undo_count = 1;
  SDL_Rect undo = play_focus_rect(gfx, ui, PLAY_FOCUS_UNDO);
  PRESS_AT(undo);
  ui->undo_count = 0;
  ui_pointer_reconcile();
  ui->undo_count = 1;
  RELEASE_OK(false);
  PRESS_AT(undo);
  ui->result = RES_WIN;
  RELEASE_OK(false);
  ui->result = RES_NONE;
  Layout board_layout = compute_layout(gfx, ui->mode);
  SDL_zero(event); event.type = SDL_MOUSEBUTTONDOWN;
  event.button.button = SDL_BUTTON_LEFT;
  event.button.x = board_layout.board.x + board_layout.board.w / 2;
  event.button.y = board_layout.board.y + board_layout.board.h / 2;
  if (!ui_pointer_prepare(&event) || ui_pointer_capture.active) UI_SMOKE_FAIL();
  RELEASE_OK(false);
  settings_open = true;
  SettingsPanelLayout settings = ui_settings_panel_layout(gfx);
  event.type = SDL_MOUSEBUTTONDOWN;
  event.button.x = settings.music_track.x + settings.music_track.w / 2;
  event.button.y = settings.music_track.y + settings.music_track.h / 2;
  if (!ui_pointer_prepare(&event) || ui_pointer_capture.active) UI_SMOKE_FAIL();
  settings_slider_drag = SETTINGS_DRAG_MUSIC;
  event.type = SDL_MOUSEBUTTONUP;
  if (!ui_pointer_prepare(&event)) UI_SMOKE_FAIL();
  settings_slider_drag = SETTINGS_DRAG_NONE;
  settings_open = false;
  ui_pointer_reconcile();
  AudioControlGeometry speaker = ui_audio_control_geometry(gfx, ui);
  event.type = SDL_MOUSEBUTTONDOWN;
  event.button.x = speaker.button.x + speaker.button.w / 2;
  event.button.y = speaker.button.y + speaker.button.h / 2;
  if (!ui_pointer_prepare(&event) || ui_pointer_capture.active) UI_SMOKE_FAIL();
  audio_control_pressed = true;
  event.type = SDL_MOUSEBUTTONUP;
  if (!ui_pointer_prepare(&event)) UI_SMOKE_FAIL();
  audio_control_pressed = false;
  /* Same rectangle, different durable record identity must not select it. */
  GamesRow rows[2] = {0};
  rows[0].entry.id = (GameAttemptId){1, 11};
  rows[1].entry.id = (GameAttemptId){1, 12};
  games_browser = (GamesBrowser){0};
  games_browser.rows = rows;
  games_browser.count = 2;
  ui->screen = APP_SCREEN_GAMES;
  GamesBrowserLayout layout = games_browser_layout(gfx);
  SDL_Rect row = {layout.list.x, layout.list.y, layout.list.w, layout.row_height};
  PRESS_AT(row);
  GamesRow swap = rows[0]; rows[0] = rows[1]; rows[1] = swap;
  RELEASE_OK(false);
  PRESS_AT(row);
  games_browser.scanning = true;
  RELEASE_OK(false);

  /* Page controls must bind the current selected attempt, not a reused row. */
  GamesBrowserLayout pages = games_browser_layout(gfx);
  if (pages.visible <= 0 || pages.visible >= 63) UI_SMOKE_FAIL();
  GamesRow page_rows[64] = {0};
  games_browser = (GamesBrowser){0};
  games_browser.rows = page_rows;
  games_browser.count = (size_t)pages.visible + 1u;
  games_browser_window = gfx;
  for (size_t i = 0; i < games_browser.count; ++i)
    page_rows[i].entry.id = (GameAttemptId){1u, (uint64_t)i + 100u};
  PRESS_AT(pages.page_next);
  RELEASE_OK(true);
  PRESS_AT(pages.page_next);
  page_rows[0].entry.id.low += 10000u;
  RELEASE_OK(false);
  PRESS_AT(pages.page_next);
  games_browser.detail_open = true;
  RELEASE_OK(false);
  games_browser.detail_open = false;
  games_browser.scanning = true;
  if (games_browser_focus_enabled(6)) UI_SMOKE_FAIL();
  games_browser.scanning = false;

  /* Exercise More through the real routing gate without invoking dialogs. */
  if (gfx->mobile_layout || gfx->width < 640) {
    ui->screen = SCR_PLAY;
    ui->result = RES_NONE;
    ui->pause_reasons = 0;
    ui_more_open_panel(ui);
    if (!ui_more_open || !ui_more_modal_owned ||
        (ui->pause_reasons & PAUSE_MODAL) == 0) UI_SMOKE_FAIL();
    if (!get_geometry(gfx,ui,&geo)) UI_SMOKE_FAIL();
    SDL_Rect restart = sdl_rect(geo.more_items[MORE_RESTART]);
    SDL_Rect hint = sdl_rect(geo.more_items[MORE_HINT]);
    PRESS_AT(restart);
    event.button.x = hint.x + hint.w / 2;
    event.button.y = hint.y + hint.h / 2;
    RELEASE_OK(false);
    if (!ui_more_open) UI_SMOKE_FAIL();
    PRESS_AT(restart);
    RELEASE_OK(true);
    SDL_Event key; SDL_zero(key);
    key.type = SDL_KEYDOWN;
    key.key.keysym.sym = SDLK_TAB;
    key.key.keysym.mod = KMOD_NONE; /* Unmodified Tab must move forward. */
    const SDL_Keymod smoke_tab_mod_before = key.key.keysym.mod;
    const SDL_Keycode smoke_tab_sym_before = key.key.keysym.sym;
    const bool more_before_tab = ui_more_open;
    const int focus_before_tab = ui_more_focus;
    const unsigned pause_before_tab = ui->pause_reasons;
    const bool tab_propagated = ui_prepare_event(&key);
    if (tab_propagated || ui_more_focus != 1) {
      fprintf(stderr,
              "More Tab smoke state: before(open=%d,focus=%d,pause=%u) "
              "after(open=%d,focus=%d,pause=%u) propagated=%d "
              "gfx_width=%d audio_width=%d screen=%d audio_screen=%d "
              "mod_before=%u mod_after=%u sym_before=%ld sym_after=%ld "
              "tab=%ld up=%ld kmod_shift=%u\n",
              more_before_tab, focus_before_tab, pause_before_tab,
              ui_more_open, ui_more_focus, (unsigned)ui->pause_reasons,
              tab_propagated, gfx->width, audio_gfx ? audio_gfx->width : -1,
              (int)ui->screen, audio_ui ? (int)audio_ui->screen : -1,
              (unsigned)smoke_tab_mod_before, (unsigned)key.key.keysym.mod,
              (long)smoke_tab_sym_before, (long)key.key.keysym.sym,
              (long)SDLK_TAB, (long)SDLK_UP, (unsigned)KMOD_SHIFT);
      UI_SMOKE_FAIL();
    }
    key.key.keysym.mod = KMOD_SHIFT;
    if (ui_prepare_event(&key) || ui_more_focus != 0) UI_SMOKE_FAIL();
    key.key.keysym.sym = SDLK_ESCAPE;
    key.key.keysym.mod = KMOD_NONE;
    if (ui_prepare_event(&key) || ui_more_open ||
        (ui->pause_reasons & PAUSE_MODAL)) UI_SMOKE_FAIL();
    if (play_keyboard_focus != PLAY_FOCUS_MORE) UI_SMOKE_FAIL();

    ui->pause_reasons = PAUSE_MANUAL | PAUSE_MODAL;
    ui_more_open_panel(ui);
    if (!ui_more_open || ui_more_modal_owned) UI_SMOKE_FAIL();
    ui_more_close(ui);
    if (ui->pause_reasons != (PAUSE_MANUAL | PAUSE_MODAL)) UI_SMOKE_FAIL();
    ui->pause_reasons = PAUSE_FOCUS;
    ui_more_open_panel(ui);
    if (!ui_more_modal_owned ||
        ui->pause_reasons != (PAUSE_FOCUS | PAUSE_MODAL)) UI_SMOKE_FAIL();
    ui_more_close(ui);
    if (ui->pause_reasons != PAUSE_FOCUS) UI_SMOKE_FAIL();

    ui->pause_reasons = 0;
    ui_more_open_panel(ui);
    if (!ui_more_open) UI_SMOKE_FAIL();
    PRESS_AT(restart);
    SDL_Event window; SDL_zero(window);
    window.type = SDL_WINDOWEVENT;
    window.window.event = SDL_WINDOWEVENT_SIZE_CHANGED;
    (void)ui_prepare_event(&window);
    if (ui_more_open || (ui->pause_reasons & PAUSE_MODAL)) UI_SMOKE_FAIL();
    RELEASE_OK(false);
  }

  /* Exercise native finger dispatch without requiring a physical digitizer. */
  settings_open = false; audio_control_popup_open = false; ui_more_open = false;
  ui->screen = SCR_TITLE; ui->pause_reasons = 0;
  ui->generating = false; ui->hint_preview_active = false;
  ui->has_session = true;
  ui_pointer_reconcile();
  uint32_t touch_window = SDL_GetWindowID(gfx->win);
  if (!touch_window) UI_SMOKE_FAIL();
  float touch_x = (first.x + first.w / 2.0f) / gfx->width;
  float touch_y = (first.y + first.h / 2.0f) / gfx->height;
  SDL_Event finger; SDL_zero(finger);
  finger.type = SDL_FINGERDOWN;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 70; finger.tfinger.fingerId = 80;
  finger.tfinger.x = touch_x; finger.tfinger.y = touch_y;
  if (!ui_touch_prepare(&finger) || finger.type != SDL_MOUSEBUTTONDOWN ||
      ui_pointer_prepare(&finger) || !ui_pointer_capture.active) UI_SMOKE_FAIL();
  SDL_zero(finger); finger.type = SDL_FINGERUP;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 70; finger.tfinger.fingerId = 80;
  finger.tfinger.x = touch_x; finger.tfinger.y = touch_y;
  if (!ui_touch_prepare(&finger) || finger.type != SDL_MOUSEBUTTONUP ||
      !ui_pointer_prepare(&finger) || ui_pointer_capture.active) UI_SMOKE_FAIL();
  SDL_zero(finger); finger.type = SDL_MOUSEBUTTONUP;
  finger.button.which = SDL_TOUCH_MOUSEID;
  if (ui_touch_prepare(&finger)) UI_SMOKE_FAIL();

  ui->screen = SCR_HELP;
  ui_pointer_reconcile();
  if (!get_geometry(gfx, ui, &geo)) UI_SMOKE_FAIL();
  SDL_Rect body = sdl_rect(geo.info_body);
  int sx = body.x + body.w / 2, sy = body.y + body.h / 2;
  SDL_zero(finger); finger.type = SDL_FINGERDOWN;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 91; finger.tfinger.fingerId = 92;
  finger.tfinger.x = (float)sx / gfx->width;
  finger.tfinger.y = (float)sy / gfx->height;
  if (!ui_touch_prepare(&finger) || ui_pointer_prepare(&finger) ||
      ui_scroll_kind != UI_SCROLL_HELP) UI_SMOKE_FAIL();
  SDL_zero(finger); finger.type = SDL_FINGERMOTION;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 91; finger.tfinger.fingerId = 92;
  finger.tfinger.x = (float)sx / gfx->width;
  finger.tfinger.y = (float)(sy - 20) / gfx->height;
  if (!ui_touch_prepare(&finger) || ui_pointer_prepare(&finger) ||
      !ui_scroll_gesture.dragging) UI_SMOKE_FAIL();
  SDL_zero(finger); finger.type = SDL_FINGERUP;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 91; finger.tfinger.fingerId = 92;
  finger.tfinger.x = (float)sx / gfx->width;
  finger.tfinger.y = (float)(sy - 20) / gfx->height;
  if (ui_touch_prepare(&finger) || ui_scroll_kind != UI_SCROLL_NONE)
    UI_SMOKE_FAIL();

  /* Board selection is deferred to a valid same-cell finger release. */
  ui->screen = SCR_PLAY; ui->session_open = true;
  ui->result = RES_NONE; ui->pause_reasons = 0;
  ui_pointer_reconcile();
  Layout touch_board = compute_layout(gfx, ui->mode);
  int bx = touch_board.board.x + touch_board.board.w / 2;
  int by = touch_board.board.y + touch_board.board.h / 2;
  SDL_zero(finger); finger.type = SDL_FINGERDOWN;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 93; finger.tfinger.fingerId = 94;
  finger.tfinger.x = (float)bx / gfx->width;
  finger.tfinger.y = (float)by / gfx->height;
  if (ui_touch_prepare(&finger) || !ui_touch_board_pending) UI_SMOKE_FAIL();
  SDL_zero(finger); finger.type = SDL_FINGERUP;
  finger.tfinger.windowID = touch_window;
  finger.tfinger.touchId = 93; finger.tfinger.fingerId = 94;
  finger.tfinger.x = (float)bx / gfx->width;
  finger.tfinger.y = (float)by / gfx->height;
  if (!ui_touch_prepare(&finger) || finger.type != SDL_MOUSEBUTTONDOWN ||
      !ui_touch_board_tap || !ui_pointer_prepare(&finger) ||
      ui_pointer_capture.active) UI_SMOKE_FAIL();

  passed = true;
done:
  ui_touch_cancel();
  ui_pointer_cancel();
  settings_slider_drag = SETTINGS_DRAG_NONE;
  audio_control_pressed = false;
  *ui = saved_ui;
  games_browser = saved_browser;
  games_browser_window = saved_browser_window;
  settings_open = saved_settings;
  audio_control_popup_open = saved_popup;
  ui_more_open = saved_more;
  ui_more_modal_owned = saved_more_owner;
  ui_more_focus = saved_more_focus;
  ui_pointer_reconcile();
#undef PRESS_AT
#undef RELEASE_OK
  return passed;
}
#undef UI_SMOKE_FAIL

typedef struct {
  bool previous, fatal, failed, attempted, opened, routing;
  StoreStatus primary_status;
  GameMigrationRecoveryRoute route;
  TextKey error;
  AppModalBinding binding;
  ProfileData backup;
} StartupRecovery;
static StartupRecovery startup_recovery;

/* Observe pending context only. The outer main pump consumes it before any
   retry; no nested dispatcher or writer is entered by a storage callback. */
static bool startup_storage_continue(void *context) {
  Gfx *gfx=(Gfx *)context;
  SDL_PumpEvents();
  return !generation_context_interrupted(gfx) && !generation_back_pending() &&
      !SDL_HasEvent(SDL_QUIT) &&
      !SDL_HasEvents(SDL_APP_TERMINATING,SDL_APP_DIDENTERFOREGROUND);
}

static void startup_apply_ready_preferences(Persistence *p, UI *ui, Gfx *gfx) {
  ui->language=p->preferences.language;
  ui->dark_theme=p->preferences.dark_theme;
  ui->reduced_motion=p->preferences.reduced_motion;
  ui->strict_mode=p->preferences.strict_mode;
  ui->auto_remove_peer_notes=p->preferences.auto_remove_peer_notes;
  ui->mode=p->preferences.mode;
  home_difficulty=p->preferences.difficulty;
  set_mode_params(ui);
  apply_window_preferences(gfx,&p->preferences,ui);
  refresh_resume_info(p,ui);
  home_focus=ui->normal_resume.can_continue ? HOME_FOCUS_CONTINUE : HOME_FOCUS_NEW;
  SDL_SetWindowTitle(gfx->win,SUDOKURA_NAME_VERSION);
}

static bool startup_recovery_open(Persistence *p, UI *ui, Gfx *gfx) {
  if (!startup_recovery_active || !p || !ui || !gfx || app_suspended ||
      !gfx->renderer_ready || startup_recovery.routing) return false;
  TextKey body=startup_recovery.previous ? T_PROFILE_RECOVER_PROMPT :
      (startup_recovery.route==GAME_MIGRATION_RECOVERY_IMPORT ?
       T_PROFILE_RECOVER_IMPORT_PROMPT : T_PROFILE_RECOVER_COLLECTION_PROMPT);
  if (startup_recovery.failed) body=T_PROFILE_IO_ERROR;
  if (startup_recovery.fatal) body=startup_recovery.error;
  AppModalRequest request={
      .kind=startup_recovery.fatal ? APP_MODAL_MESSAGE : APP_MODAL_RECOVERY,
      .action=startup_recovery.fatal ? APP_MODAL_ACTION_NONE : APP_MODAL_RECOVER_PROFILE,
      .binding=ui_modal_current_binding(p,ui),
      .title=T_STORAGE_ERROR,.body=body,
      .buttons={T_QUIT,startup_recovery.failed ? T_RETRY_SAVE : T_RECOVER},
      .button_count=startup_recovery.fatal ? 1u : 2u,
      .destructive_buttons=startup_recovery.fatal ? 0u : 2u};
  if (!ui_modal_open_request(gfx,ui,&request)) return false;
  startup_recovery.binding=request.binding;
  startup_recovery.opened=true;
  return true;
}

static void startup_recovery_begin(Persistence *p, UI *ui, Gfx *gfx) {
  startup_recovery=(StartupRecovery){0};
  startup_recovery_active=false;
  if (p->lock_status==STORE_LOCK_ACQUIRED &&
      (p->profile_status==STORE_CORRUPT || p->profile_status==STORE_NOT_FOUND) &&
      profile_load_file(p->profile_backup_path,&startup_recovery.backup)==STORE_OK) {
    startup_recovery.previous=true;
    startup_recovery.primary_status=p->profile_status;
    startup_recovery_active=true;
  } else if (p->lock_status==STORE_LOCK_ACQUIRED && !p->enabled &&
             p->profile_status==STORE_IO_ERROR) {
    startup_recovery.routing=true;
    startup_recovery_active=true;
  } else {
    startup_recovery.error=persistence_startup_error_key(p);
    startup_recovery.fatal=startup_recovery.error!=T_COUNT;
    startup_recovery_active=startup_recovery.fatal;
  }
  if (startup_recovery_active) {
    audio_set_focus_paused(true);
    (void)startup_recovery_open(p,ui,gfx);
  }
}

/* Consent names a verified backup, never whatever backup happens to exist
   later. A failed prior rename may be retried only for that same candidate. */
static bool startup_recovery_target_valid(const Persistence *p) {
  if (!p || p->enabled || p->lock_status!=STORE_LOCK_ACQUIRED ||
      !startup_recovery_active || startup_recovery.fatal) return false;
  if (startup_recovery.previous) {
    ProfileData backup,primary;
    if (profile_load_file(p->profile_backup_path,&backup)!=STORE_OK ||
        !profile_encoded_equal(&backup,&startup_recovery.backup)) return false;
    StoreStatus status=profile_load_file(p->profile_path,&primary);
    return status==startup_recovery.primary_status ||
        (startup_recovery.attempted && status==STORE_OK &&
         profile_encoded_equal(&primary,&startup_recovery.backup));
  }
  /* The action revalidates the current route with cancellation enabled. */
  return startup_recovery.route==GAME_MIGRATION_RECOVERY_IMPORT ||
         startup_recovery.route==GAME_MIGRATION_RECOVERY_COLLECTION;
}

static void startup_recovery_dispatch(Persistence *p, UI *ui, Gfx *gfx,
                                       const AppModalResult *choice) {
  if (!p || !ui || !gfx || app_suspended || !gfx->renderer_ready ||
      ui_modal.active || ui_modal_has_pending() ||
      !choice || choice->action!=APP_MODAL_RECOVER_PROFILE ||
      choice->resolution!=APP_MODAL_CHOSEN || choice->button!=1 ||
      !startup_recovery_active || startup_recovery.fatal ||
      !app_modal_binding_equal(choice->binding,startup_recovery.binding) ||
      !app_modal_binding_equal(choice->binding,ui_modal_current_binding(p,ui)))
    return;
  if (!startup_storage_continue(gfx)) {
    ui_modal_invalidate();
    startup_recovery.opened=false;
    return;
  }
  StoreStatus status=STORE_IO_ERROR;
  if (startup_recovery_target_valid(p)) {
    if (!startup_storage_continue(gfx)) {
      status=STORE_CANCELLED;
    } else {
      startup_recovery.attempted=true;
      status=startup_recovery.previous ? persistence_restore_previous(p) :
          persistence_restore_missing_hot(p,startup_recovery.route,
                                          startup_storage_continue,gfx);
    }
  }
  if (status==STORE_OK) {
    startup_recovery_active=false;
    startup_recovery=(StartupRecovery){0};
    startup_loading_active=true;
    audio_set_focus_paused(true);
  } else if (status==STORE_CANCELLED) {
    ui_modal_invalidate();
    startup_recovery.opened=false;
  } else {
    startup_recovery.failed=true;
    startup_recovery.opened=false;
    (void)startup_recovery_open(p,ui,gfx);
  }
}

/* Default Quit/Back closes the app without writing. Lifecycle/layout
   invalidation advances generation: reopen consent instead of treating that
   cancellation as a user Quit. No nested SDL polling or background writes. */
static bool startup_recovery_poll(Persistence *p, UI *ui, Gfx *gfx) {
  if (!startup_recovery_active || ui_modal.active || ui_modal_has_pending())
    return true;
  if (!startup_storage_continue(gfx)) return true;
  if (startup_recovery.routing) {
    StoreStatus status=persistence_missing_hot_recovery_route(
        p,&startup_recovery.route,startup_storage_continue,gfx);
    if (status==STORE_CANCELLED) return true;
    startup_recovery.routing=false;
    if (status!=STORE_OK) {
      startup_recovery.error=persistence_startup_error_key(p);
      startup_recovery.fatal=true;
    }
  }
  if (startup_recovery.opened &&
      startup_recovery.binding.generation==ui_modal_generation) return false;
  startup_recovery.opened=false;
  if (app_suspended || !gfx->renderer_ready) return true;
  return startup_recovery_open(p,ui,gfx);
}

#include "accessibility_ui.inc"

/* Smoke uses an isolated event queue, not the live application pump.
   Drain window setup notifications after pumping the real display backend.
   Do not suppress the production generation context guard. */
static void journey_smoke_settle_window(void) {
  SDL_PumpEvents();
  SDL_FlushEvent(SDL_WINDOWEVENT);
}

static void journey_smoke_request_target(Persistence *p,Game *game,UI *ui,
                                         Gfx *gfx,bool target_daily) {
  if (target_daily) home_daily_game(p,game,ui,gfx);
  else home_new_game(p,game,ui,gfx);
  for (int i=0;i<16 && home_daily_scan.active;++i)
    home_daily_scan_pump(p,game,ui,gfx);
}

/* A saved target may already occupy its own hot slot. Loading it must
   still protect an unrelated pencil-only working copy in the other mode.
   Exercise the actual browser, not just its keep predicate. */
static bool journey_smoke_load_saved(Persistence *p,Game *game,UI *ui,
                                     Gfx *gfx,GameAttemptId id,bool daily) {
  int cell=-1;
  for (int i=0;i<81;++i) if (!game->fixed[i]) {cell=i;break;}
  if (cell<0 || !ui->session_open || ui->is_daily==daily ||
      !apply_player_input(game,ui,cell/9,cell%9,7,true) ||
      ui->attempt_started || !checkpoint_current_session(p,game,ui) ||
      !go_home_checked(p,game,ui,gfx)) return false;
  const ProfileSlot *other=daily?&p->profile.normal:&p->profile.daily;
  GameAttemptId leaving=other->attempt_id;
  ProfileData previous;
  if (!journey_slot_needs_keep(other) ||
      profile_load_file(p->profile_path,&previous)!=STORE_OK ||
      !profile_encoded_equal(&previous,&p->profile)) return false;
  /* The same-slot Normal New gate must also protect a note-only board. */
  if (!ui->is_daily) {
    home_new_game(p,game,ui,gfx);
    if (!ui_modal.active || ui_modal.request.action!=APP_MODAL_NEW_KEEP)
      return false;
    ui_modal_select(0);
    if (ui_modal.active || ui_modal_has_pending() ||
        !profile_encoded_equal(&previous,&p->profile)) return false;
  }
  /* Browse a finished record, choose Replay, then back out when asked
     about the unrelated pencil session. Both records must survive. */
  GameAttemptId terminal_id={7,11};
  GameLibraryRecord terminal;
  ProfileSession finished=other->value;
  finished.started=true;
  finished.session.status=SESSION_INTERRUPTED;
  if (!game_library_make_exact(&terminal,terminal_id,1,&finished,true) ||
      game_library_save(p->profile_directory,&terminal)!=STORE_OK ||
      !games_browser_open_focused(p,game,ui,gfx,terminal_id,true)) return false;
  for (int i=0;i<16 && games_browser.scanning;++i)
    (void)games_browser_scan_pump(p,gfx);
  if (!games_browser_replay_selected(p,game,ui,gfx) ||
      ui_modal.request.action!=APP_MODAL_REPLAY) return false;
  ui_modal_select(1);
  AppModalResult replay={0};
  if (!ui_modal_take_result(&replay) ||
      games_browser_replay_confirmed(p,game,ui,gfx,replay.binding,false) ||
      !ui_modal.active || ui_modal.request.action!=APP_MODAL_REPLAY_KEEP ||
      !game_attempt_id_equal(games_replay_gate.departing_id,leaving)) return false;
  ui_modal_select(0);
  if (ui_modal.active || ui_modal_has_pending() ||
      !profile_encoded_equal(&previous,&p->profile) ||
      profile_load_file(p->profile_path,&previous)!=STORE_OK ||
      !profile_encoded_equal(&previous,&p->profile) ||
      game_library_load(p->profile_directory,terminal_id,&terminal)!=STORE_OK ||
      terminal.result.status!=SESSION_INTERRUPTED || terminal.revision!=1)
    return false;
  games_browser_close(p,game,ui);
  char terminal_hex[33],terminal_path[512];
  game_attempt_id_hex(terminal_id,terminal_hex);
  int written=snprintf(terminal_path,sizeof(terminal_path),"%s/games/%s.dat",
                       p->profile_directory,terminal_hex);
  if (written<0 || (size_t)written>=sizeof(terminal_path) ||
      !store_remove_file(terminal_path)) return false;
  if (!games_browser_open_focused(p,game,ui,gfx,id,false)) return false;
  for (int i=0;i<16 && games_browser.scanning;++i)
    (void)games_browser_scan_pump(p,gfx);
  if (games_browser.scanning || games_browser.selected>=games_browser.count ||
      !game_attempt_id_equal(games_browser.rows[games_browser.selected].entry.id,id))
    return false;
  for (int attempt=0;attempt<3;++attempt) {
    if (games_browser_activate(p,game,ui,gfx) || !ui_modal.active ||
        ui_modal.request.action!=APP_MODAL_LOAD_KEEP) return false;
    ui_modal_select(attempt?2u:0u);
    if (!attempt) {
      if (ui_modal.active || ui_modal_has_pending() ||
          !profile_encoded_equal(&previous,&p->profile)) return false;
    } else {
      AppModalResult choice={0};
      if (!ui_modal_take_result(&choice)) return false;
      if (attempt==1) {
        /* The selected row disappeared between consent and dispatch. */
        size_t selected=games_browser.selected;
        games_browser.selected=games_browser.count;
        bool loaded=games_browser_load_chosen(p,game,ui,gfx,&choice);
        games_browser.selected=selected;
        ProfileData unchanged;
        if (loaded || !profile_encoded_equal(&previous,&p->profile) ||
            profile_load_file(p->profile_path,&unchanged)!=STORE_OK ||
            !profile_encoded_equal(&previous,&unchanged)) return false;
        continue;
      }
      if (!games_browser_load_chosen(p,game,ui,gfx,&choice)) return false;
      /* Deferred selection is one-shot even after the browser is closed. */
      if (games_browser_load_chosen(p,game,ui,gfx,&choice)) return false;
    }
  }
  ProfileData disk;
  GameLibraryRecord absent;
  if (ui->screen!=SCR_PLAY || !ui->session_open || ui->is_daily!=daily ||
      !game_attempt_id_equal(p->active_attempt_id,id) || other->present ||
      game_library_load(p->profile_directory,leaving,&absent)!=STORE_NOT_FOUND ||
      profile_load_file(p->profile_path,&disk)!=STORE_OK ||
      !profile_encoded_equal(&disk,&p->profile) ||
      disk.result_count!=previous.result_count) return false;
  /* Reopen the current attempt itself: it must Resume without a Keep gate. */
  if (!games_browser_open_focused(p,game,ui,gfx,id,false)) return false;
  for (int i=0;i<16 && games_browser.scanning;++i)
    (void)games_browser_scan_pump(p,gfx);
  return !games_browser.scanning && games_browser_activate(p,game,ui,gfx) &&
      !ui_modal.active && ui->screen==SCR_PLAY &&
      game_attempt_id_equal(p->active_attempt_id,id) && !ui->attempt_started;
}

/* Start from the actual retained, pencil-only session restored by Load. */
static bool retained_input_smoke(Persistence *p,Game *game,UI *ui,Gfx *gfx) {
  int cell=-1, given=-1;
  for (int i=0;i<81 && cell<0;++i) {
    if (game->fixed[i]) continue;
    for (int j=(i/9)*9;j<(i/9+1)*9;++j)
      if (game->fixed[j]) {cell=i;given=j;break;}
  }
  if (cell<0 || ui->attempt_started) return false;
  ui->running_since_ms=UINT64_MAX; /* Freeze elapsed time without pausing input. */
  ui->sel_r=cell/9;ui->sel_c=cell%9;ui->notes_mode=false;ui->strict_mode=true;
  int duplicate=game->puzzle[given],digit=game->solution[cell];
  if (!apply_player_input(game,ui,cell/9,cell%9,duplicate,false) ||
      !ui->attempt_started || !checkpoint_current_session(p,game,ui)) return false;
  ProfileData disk;
  if (profile_load_file(p->profile_path,&disk)!=STORE_OK ||
      !(ui->is_daily?disk.daily:disk.normal).value.started ||
      apply_player_input(game,ui,cell/9,cell%9,duplicate,false) ||
      apply_player_input(game,ui,given/9,given%9,duplicate,false) ||
      !apply_player_input(game,ui,cell/9,cell%9,digit,false) ||
      !games_browser_save_current(p,game,ui,gfx)) return false;
  const ProfileSlot *slot=ui->is_daily?&p->profile.daily:&p->profile.normal;
  uint64_t revision=slot->revision;
  uint16_t undo=ui->undo_count;
  Game original=*game;
  save_policy_mark(&p->save_policy,SAVE_DIRTY_PREFERENCES,now_ms());
  SavePolicy scheduled=p->save_policy;
  int previous_focus=play_keyboard_focus;
  play_keyboard_focus=PLAY_FOCUS_NUMBER_1+digit-1;
  int stages=0;
  for (int i=0;i<10;++i) {
    if (i%2) {
      if (!activate_play_focus(p,game,ui,gfx)) return false;
    } else if (apply_player_input(game,ui,cell/9,cell%9,digit,false)) {
      ++stages;
      (void)stage_current_session(p,game,ui);
    }
  }
  play_keyboard_focus=previous_focus;
  if (stages || slot->revision!=revision || ui->undo_count!=undo ||
      memcmp(original.puzzle,game->puzzle,sizeof(original.puzzle)) ||
      memcmp(original.notes,game->notes,sizeof(original.notes)) ||
      p->save_policy.dirty_mask!=scheduled.dirty_mask ||
      p->save_policy.last_change_ms!=scheduled.last_change_ms ||
      !persistence_flush(p) ||
      profile_load_file(p->profile_path,&disk)!=STORE_OK ||
      !profile_encoded_equal(&disk,&p->profile) ||
      game_library_verify_retained_snapshot(p->profile_directory,slot)!=STORE_OK)
    return false;
  fprintf(stdout,"Retained input: 10 repeats, 0 input stages, 0 revision increments\n");
  return true;
}

/* Run only on disposable profiles. Drive the same Home, modal and deferred
   handlers used by pointer, keyboard and semantic commands. */
static bool journey_pencil_smoke_case(Gfx *gfx,const Game *fixture,bool daily,
                                      bool save) {
  char root[96];
  snprintf(root,sizeof(root),".sudokura-pencil-%llu-%d-%d",
      (unsigned long long)SDL_GetPerformanceCounter(),(int)daily,(int)save);
#if defined(_WIN32)
  if (_mkdir(root)!=0) return false;
#else
  if (mkdir(root,0700)!=0) return false;
#endif
  Persistence *p=calloc(1,sizeof(*p));
  if (!p) return false;
  UI ui;
  Game game=*fixture;
  app_state_init(&ui);app_clock_reset(&ui,now_ms());set_mode_params(&ui);
  ui.screen=SCR_PLAY;ui.session_open=true;ui.has_session=true;ui.is_daily=daily;
  bool ok=true;
  if (daily) {
    int year=0,month=0,day=0;
    ok=local_date(&year,&month,&day);
    if (ok) {
      ui.daily_year=year-1;ui.daily_month=1;ui.daily_day=1;
      ok=game_new_daily(&game,ui.daily_year,ui.daily_month,ui.daily_day);
    }
  }
  const char *stage="initial setup";
  int cell=-1,second=-1;
  for (int i=0;i<81;++i) if (!game.fixed[i]) {
    if (cell<0) cell=i;
    else {second=i;break;}
  }
  p->enabled=true;profile_defaults(&p->profile);
  p->preferences=p->profile.preferences;save_policy_init(&p->save_policy);
  snprintf(p->profile_directory,sizeof(p->profile_directory),"%s",root);
  snprintf(p->profile_path,sizeof(p->profile_path),"%s/profile.dat",root);
  snprintf(p->profile_backup_path,sizeof(p->profile_backup_path),"%s/profile.dat.bak",root);
  ProfileSlot *source=daily?&p->profile.daily:&p->profile.normal;
  GameAttemptId id={0,0};
  ProfileData disk;
  GameLibraryRecord archived;
  AppModalResult choice={0};
  Persistence *old_p=audio_persistence;
  UI *old_ui=audio_ui;
  Game *old_game=audio_game;
  Gfx *old_gfx=audio_gfx;
  audio_persistence=p;audio_ui=&ui;audio_game=&game;audio_gfx=gfx;
  stage="note input and checkpoint";
  if (ok) ok=cell>=0 && second>=0 && checkpoint_current_session(p,&game,&ui) &&
      !journey_slot_needs_keep(source) &&
      apply_player_input(&game,&ui,cell/9,cell%9,7,true) &&
      apply_player_input(&game,&ui,second/9,second%9,7,true) &&
      apply_history_action(&game,&ui,APP_ACTION_UNDO) &&
      ui.undo_count>0 && ui.redo_count>0 && game.notes[cell]!=0 &&
      game.notes[second]==0 &&
      !ui.attempt_started && checkpoint_current_session(p,&game,&ui) &&
      !source->value.started && journey_slot_needs_keep(source) &&
      games_browser_load_keep_required(source,false) &&
      !games_browser_load_keep_required(source,true) &&
      games_browser_replay_keep_required(source);
  if (ok) stage="Home checkpoint";
  if (ok) ok=go_home_checked(p,&game,&ui,gfx) && ui.screen==SCR_TITLE &&
      !ui.session_open && profile_load_file(p->profile_path,&disk)==STORE_OK &&
      profile_encoded_equal(&disk,&p->profile);
  id=source->attempt_id;
  ProfileSlot original=*source;
  if (ok) {
    stage="cold Home checkpoint and started-attempt control";
    const ProfileSlot *cold=daily?&disk.daily:&disk.normal;
    ProfileSlot started=*cold;
    Game control_game=cold->value.session.game;
    UI control_ui;
    app_state_init(&control_ui);app_clock_reset(&control_ui,now_ms());
    set_mode_params(&control_ui);
    control_ui.screen=SCR_PLAY;control_ui.session_open=true;
    /* A real first digit followed by Undo must still require consent. */
    ok=apply_player_input(&control_game,&control_ui,second/9,second%9,
                         control_game.solution[second],false) &&
       control_ui.attempt_started &&
       apply_history_action(&control_game,&control_ui,APP_ACTION_UNDO) &&
       control_ui.attempt_started;
    started.value.started=control_ui.attempt_started;
    memset(started.value.session.game.notes,0,sizeof(started.value.session.game.notes));
    started.value.undo_count=started.value.redo_count=0;
    ok=ok && journey_slot_needs_keep(&started) &&
       !cold->value.started && cold->value.undo_count>0 && cold->value.redo_count>0 &&
       cold->value.session.game.notes[cell]!=0 &&
       game_attempt_id_equal(cold->attempt_id,id) &&
       journey_slot_needs_keep(cold);
  }
  if (ok && daily) {
    stage="older Daily to today keeps the source on Cancel";
    home_daily_game(p,&game,&ui,gfx);
    ok=ui_modal.active && ui_modal.request.action==APP_MODAL_DAILY;
    if (ok) {
      ui_modal_select(2);
      ok=ui_modal_take_result(&choice);
    }
    if (ok) {
      home_daily_dispatch(p,&game,&ui,gfx,&choice);
      for (int i=0;i<16 && home_daily_scan.active;++i)
        home_daily_scan_pump(p,&game,&ui,gfx);
      ok=ui_modal.active && ui_modal.request.action==APP_MODAL_JOURNEY_SWITCH &&
         journey_switch.source_daily;
    }
    if (ok) {
      ui_modal_select(0);
      ok=!ui_modal.active && !ui_modal_has_pending() &&
         profile_encoded_equal(&disk,&p->profile) &&
         profile_load_file(p->profile_path,&disk)==STORE_OK &&
         profile_encoded_equal(&disk,&p->profile);
    }
  }
  /* Open the actual cross-domain action and finish its small Daily scan.
     A stale date is a separate guard from the departing revision. */
  int choices=daily?3:4;
  for (int attempt=0;ok && attempt<choices;++attempt) {
    stage="open cross-domain keep modal";
    journey_smoke_settle_window();
    journey_smoke_request_target(p,&game,&ui,gfx,!daily);
    ok=ui_modal.active && ui_modal.request.action==APP_MODAL_JOURNEY_SWITCH &&
       source->present && source->revision==original.revision;
    if (!ok) break;
    if (attempt==0) {
      stage="Cancel leaves the source";
      ui_modal_select(0); /* Cancel is not a deferred mutation. */
      ok=!ui_modal.active && !ui_modal_has_pending() &&
         profile_load_file(p->profile_path,&disk)==STORE_OK &&
         profile_encoded_equal(&disk,&p->profile);
    } else if (attempt==1) {
      stage="stale source revision";
      ui_modal_select(1);
      ok=ui_modal_take_result(&choice);
      if (ok) {
        ++source->revision; /* The queued choice must not follow a newer slot. */
        journey_switch_dispatch(p,&game,&ui,gfx,&choice);
        --source->revision;
        ok=source->present && !source->retained && ui.screen==SCR_TITLE &&
           !ui_modal.active && !ui_modal_has_pending();
      }
    } else if (!daily && attempt==2) {
      stage="stale Daily date";
      ui_modal_select(1);
      ok=ui_modal_take_result(&choice);
      if (ok) {
        /* Simulate midnight by invalidating the captured local date, never
           by changing the host clock or the stored session. */
        --journey_switch.year;
        journey_switch_dispatch(p,&game,&ui,gfx,&choice);
        ok=source->present && !source->retained &&
           source->revision==original.revision && ui.screen==SCR_TITLE &&
           ui_modal.active && ui_modal.request.body==T_DAILY_DATE_CHANGED &&
           profile_load_file(p->profile_path,&disk)==STORE_OK &&
           profile_encoded_equal(&disk,&p->profile);
        ui_modal_cancel_current();
      }
    } else {
      stage=save?"Save and retry":"explicit Discard";
      ui_modal_select(save?1u:2u);
      ok=ui_modal_take_result(&choice);
      if (ok && save) {
        /* The archive write can succeed while linking its profile fails.
           Retry with the original path must acknowledge the same attempt. */
        snprintf(p->profile_path,sizeof(p->profile_path),"%s/missing/profile.dat",root);
        journey_switch_dispatch(p,&game,&ui,gfx,&choice);
        snprintf(p->profile_path,sizeof(p->profile_path),"%s/profile.dat",root);
        ok=source->present && !source->value.started && !source->retained &&
           game_attempt_id_equal(source->attempt_id,id) &&
           source->value.session.game.notes[cell]==original.value.session.game.notes[cell] &&
           ui_modal.active && ui_modal.request.action==APP_MODAL_JOURNEY_SWITCH &&
           journey_switch.retry;
        if (ok) {
          ui_modal_select(1);ok=ui_modal_take_result(&choice);
        }
      }
      if (ok) {
        stage="dispatch and target activation";
        journey_smoke_settle_window();
        journey_switch_dispatch(p,&game,&ui,gfx,&choice);
        for (int i=0;i<16 && home_daily_scan.active;++i)
          home_daily_scan_pump(p,&game,&ui,gfx);
        /* A real compositor can deliver a new configure/focus event during
           generation. Cancellation is expected in that case, not a save
           error. Verify the completed decision before retrying ONLY the
           target action; never dispatch the old choice a second time. */
        for (int retry=0;retry<3 && ui.screen==SCR_TITLE &&
             !ui_modal.active && ui.toast_on &&
             strcmp(ui.toast,tr(ui.language,T_GENERATION_CANCELLED))==0;++retry) {
          stage="verified generation cancellation";
          ok=profile_load_file(p->profile_path,&disk)==STORE_OK &&
             profile_encoded_equal(&disk,&p->profile) &&
             disk.result_count==0 &&
             (save ? (source->present && source->retained &&
                      game_attempt_id_equal(source->attempt_id,id) &&
                      game_library_verify_retained_snapshot(root,source)==STORE_OK)
                   : (!source->present &&
                      game_library_load(root,id,&archived)==STORE_NOT_FOUND));
          if (!ok) break;
          SDL_Delay(25);
          journey_smoke_settle_window();
          stage="fresh target request after cancellation";
          ui.toast_on=false;
          journey_smoke_request_target(p,&game,&ui,gfx,!daily);
        }
        if (ok) ok=ui.screen==SCR_PLAY && ui.session_open && ui.is_daily!=daily &&
           profile_load_file(p->profile_path,&disk)==STORE_OK &&
           profile_encoded_equal(&disk,&p->profile) && disk.result_count==0;
        if (ok) {
          stage="repeat old choice cannot activate again";
          journey_switch_dispatch(p,&game,&ui,gfx,&choice);
          ok=profile_encoded_equal(&disk,&p->profile) &&
             ui.screen==SCR_PLAY && ui.is_daily!=daily;
        }
      }
    }
  }
  if (ok && save) {
    stage="verify archive and cold restore";
    const ProfileSlot *cold=daily?&disk.daily:&disk.normal;
    ok=cold->present && cold->retained && cold->value.explicitly_saved &&
       !cold->value.started && cold->revision>original.revision &&
       game_attempt_id_equal(cold->attempt_id,id) &&
       game_library_verify_retained_snapshot(root,cold)==STORE_OK &&
       game_library_load(root,id,&archived)==STORE_OK &&
       archived.exact.undo_count==original.value.undo_count &&
       archived.exact.redo_count==original.value.redo_count &&
       archived.exact.session.game.notes[cell]==original.value.session.game.notes[cell] &&
       archived.result.status==SESSION_ACTIVE;
    if (ok) {
      p->profile=disk;p->game_cache[0].valid=p->game_cache[1].valid=false;
      persistence_refresh_normal(p);
      stage="load saved target through the other-mode keep gate";
      ok=journey_smoke_load_saved(p,&game,&ui,gfx,id,daily) &&
         ui.session_open && !ui.attempt_started && ui.is_daily==daily &&
         game_attempt_id_equal(p->active_attempt_id,id) &&
         game.notes[cell]==original.value.session.game.notes[cell] &&
         ui.undo_count==original.value.undo_count && ui.redo_count==original.value.redo_count;
      if (ok) {
        stage="retained input persistence";
        ok=retained_input_smoke(p,&game,&ui,gfx);
      }
    }
  } else if (ok) {
    stage="discard has no archive or result";
    ok=!(daily?disk.daily.present:disk.normal.present) &&
       game_library_load(root,id,&archived)==STORE_NOT_FOUND;
  }
  ui_modal_invalidate();
  if (ui.screen==APP_SCREEN_GAMES) games_browser_close(p,&game,&ui);
  if (home_daily_scan.active) home_daily_cancel();
  journey_switch=(JourneySwitch){0};
  home_daily_intent.active=false;home_daily_rollover.active=false;
  audio_persistence=old_p;audio_ui=old_ui;audio_game=old_game;audio_gfx=old_gfx;
  if (game_attempt_id_valid(id)) {
    char hex[33],path[192];
    game_attempt_id_hex(id,hex);
    snprintf(path,sizeof(path),"%s/games/%s.dat",root,hex);(void)store_remove_file(path);
    snprintf(path,sizeof(path),"%s/games/%s.dat.bak",root,hex);(void)store_remove_file(path);
  }
  (void)store_remove_file(p->profile_path);(void)store_remove_file(p->profile_backup_path);
  char folder[128];snprintf(folder,sizeof(folder),"%s/games",root);
#if defined(_WIN32)
  (void)_rmdir(folder);(void)_rmdir(root);
#else
  (void)rmdir(folder);(void)rmdir(root);
#endif
  free(p);
  if (!ok) fprintf(stderr,
      "Pencil switch fixture failed (daily=%d save=%d stage=%s screen=%d modal=%d toast=%s)\n",
      (int)daily,(int)save,stage,(int)ui.screen,(int)ui_modal.active,ui.toast);
  else fprintf(stdout,"Pencil switch fixture passed (daily=%d save=%d)\n",
               (int)daily,(int)save);
  return ok;
}

static bool home_labels_smoke(void) {
  UI ui;
  app_state_init(&ui);
  if (home_labels(&ui).resume!=T_CONTINUE || home_labels(&ui).daily!=T_DAILY)
    return false;
  ui.normal_resume.can_continue=true;
  if (home_labels(&ui).resume!=T_CONTINUE_NORMAL) return false;
  ui.daily_resume.present=true;
  ui.daily_resume.can_continue=true;
  if (!local_date(&ui.daily_resume.year,&ui.daily_resume.month,&ui.daily_resume.day))
    return false;
  ui.normal_resume=ui.daily_resume;
  ui.normal_resume.daily=true;
  if (home_labels(&ui).resume!=T_CONTINUE_DAILY || home_labels(&ui).daily!=T_CONTINUE_DAILY)
    return false;
  ui.daily_resume.can_continue=false;
  ui.daily_resume.completed=true;
  if (home_labels(&ui).daily!=T_DAILY_RESULT) return false;
  ui.daily_resume.won=true;
  if (home_labels(&ui).daily!=T_DAILY_COMPLETE) return false;
  --ui.daily_resume.year;
  if (home_labels(&ui).daily!=T_DAILY) return false;
  ui.daily_resume.completed=false;
  ui.daily_resume.can_continue=true;
  return home_labels(&ui).daily==T_CHOOSE_DAILY;
}

static bool journey_pencil_replacement_smoke(Gfx *gfx,const Game *fixture) {
  for (int domain=0;domain<2;++domain)
    for (int save=0;save<2;++save)
      if (!journey_pencil_smoke_case(gfx,fixture,domain!=0,save!=0)) return false;
  return true;
}

int main(int argc, char **argv) {
  double process_start_ms=wall_clock_ms();
  const char *font_cli = NULL;
  const char *screenshot_dir = NULL;
  bool smoke_test = false;
  bool desktop_benchmark = false;
  bool startup_timings = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--font") && i + 1 < argc)
      font_cli = argv[++i];
    else if (!strcmp(argv[i], "--smoke-test"))
      smoke_test = true;
    else if (!strcmp(argv[i], "--desktop-benchmark"))
      desktop_benchmark = true;
    else if (!strcmp(argv[i], "--startup-timings"))
      startup_timings = true;
    else if (!strcmp(argv[i], "--render-screenshots") && i + 1 < argc)
      screenshot_dir = argv[++i];
  }

  Gfx g;
  if (!app_init(&g, font_cli)) return 1;
  double initialized_at_ms=wall_clock_ms();
  Game game;
  memset(&game, 0, sizeof(game));
  UI ui;
  app_state_init(&ui);
  app_clock_reset(&ui, now_ms());
  set_mode_params(&ui);
  home_difficulty = DIFFICULTY_MEDIUM;

  if(desktop_benchmark){
    int result=run_desktop_benchmark(&g,&game,&ui,process_start_ms);
    app_shutdown(&g);
    return result;
  }

  if (smoke_test || screenshot_dir) {
    if (!game_new(&game, 110u)) {
      fprintf(stderr, "smoke fixture generation failed\n");
      app_shutdown(&g);
      return 1;
    }
    ui.has_session = true;
    ui.screen = SCR_TITLE;
    app_frame(&g, &game, &ui);
    ui.screen = SCR_PLAY;
    app_frame(&g, &game, &ui);
    if (smoke_test) {
      if(!journey_browser_smoke()) { fprintf(stderr,"Journey family/filter regression\n");app_shutdown(&g);return 1; }
      Persistence settings_persistence;
      memset(&settings_persistence, 0, sizeof(settings_persistence));
      settings_persistence.enabled = true;
      preferences_defaults(&settings_persistence.preferences);
      settings_persistence.profile.preferences =
          settings_persistence.preferences;
      save_policy_init(&settings_persistence.save_policy);

      if (!home_labels_smoke()) {
        fprintf(stderr,"Home label resolution failed\n");app_shutdown(&g);return 1;
      }
      if (!journey_pencil_replacement_smoke(&g,&game)) {
        fprintf(stderr,"Pencil replacement smoke regression\n");
        app_shutdown(&g);return 1;
      }

      /* A failed capture cannot abandon a live attempt. Retry must recover
         its actual progress before the exit confirmation can be offered. */
      {
        Persistence probe = {0};
        UI exit_ui;
        Game exit_game = game;
        app_state_init(&exit_ui);
        app_clock_reset(&exit_ui, now_ms());
        exit_ui.screen = SCR_PLAY;
        exit_ui.session_open = true;
        exit_ui.has_session = true;
        exit_ui.attempt_started = true;
        int entry = -1, note = -1;
        for (int cell = 0; cell < 81; ++cell) {
          if (!exit_game.fixed[cell]) {
            if (entry < 0) entry = cell;
            else { note = cell; break; }
          }
        }
        if (entry < 0 || note < 0 ||
            !game_place(&exit_game, entry / 9, entry % 9,
                        exit_game.solution[entry], false) ||
            !game_toggle_note(&exit_game, note / 9, note % 9, 3)) {
          fprintf(stderr, "exit save gate fixture progress regression\n");
          app_shutdown(&g); return 1;
        }
        probe.enabled = true;
        preferences_defaults(&probe.preferences);
        profile_defaults(&probe.profile);
        probe.profile.preferences = probe.preferences;
        save_policy_init(&probe.save_policy);
        SessionState initial;
        if (!capture_session(&initial, &exit_game, &exit_ui, now_ms()) ||
            !profile_slot_set(&probe.profile.normal, &initial, false)) {
          fprintf(stderr, "exit save gate fixture session regression\n");
          app_shutdown(&g); return 1;
        }
        probe.active_attempt_id = (GameAttemptId){177, 178};
        probe.profile.normal.attempt_id = probe.active_attempt_id;
        probe.profile.normal.revision = 4;
        unsigned long long nonce = (unsigned long long)SDL_GetPerformanceCounter();
        char path[PATH_MAX], backup[PATH_MAX];
        snprintf(path, sizeof(path), ".sudokura-exit-smoke-%llu.dat", nonce);
        snprintf(backup, sizeof(backup), ".sudokura-exit-smoke-%llu.dat.bak", nonce);
        if (store_file_exists(path) || store_file_exists(backup)) {
          fprintf(stderr, "exit save gate fixture path collision\n");
          app_shutdown(&g); return 1;
        }
        snprintf(probe.profile_path, sizeof(probe.profile_path),
                 ".sudokura-exit-smoke-%llu-missing/profile.dat", nonce);
        snprintf(probe.profile_backup_path, sizeof(probe.profile_backup_path),
                 ".sudokura-exit-smoke-%llu-missing/profile.dat.bak", nonce);
        probe.profile.codec_version = 0; /* Inject capture failure. */
        bool guarded = !request_exit(&probe, &exit_game, &exit_ui, &g) &&
            probe.capture_failed && exit_ui.session_open &&
            probe.profile.normal.value.session.status == SESSION_ACTIVE &&
            ui_modal.active && ui_modal.request.action == APP_MODAL_EXIT &&
            ui_modal.request.button_count == 3;
        ui_modal_cancel_current(); /* Back must preserve the attempt. */
        bool capture_retry_failed =
            !persistence_retry_current(&probe, &exit_game, &exit_ui) &&
            probe.capture_failed && exit_ui.session_open;
        probe.profile.codec_version = SUDOKURA_PROFILE_CONTENT_VERSION;
        bool disk_retry_failed =
            !persistence_retry_current(&probe, &exit_game, &exit_ui) &&
            !probe.capture_failed && exit_ui.session_open &&
            save_policy_dirty(&probe.save_policy);
        snprintf(probe.profile_path, sizeof(probe.profile_path), "%s", path);
        snprintf(probe.profile_backup_path, sizeof(probe.profile_backup_path),
                 "%s", backup);
        bool recovered = persistence_retry_current(&probe, &exit_game, &exit_ui);
        ProfileData disk;
        bool preserved = recovered &&
            profile_load_file(path, &disk) == STORE_OK &&
            disk.normal.present && disk.normal.value.started &&
            disk.normal.value.session.status == SESSION_ACTIVE &&
            disk.normal.value.session.game.puzzle[entry] ==
                exit_game.puzzle[entry] &&
            disk.normal.value.session.game.notes[note] ==
                exit_game.notes[note] &&
            !probe.capture_failed && !save_policy_dirty(&probe.save_policy);
        bool confirmed = preserved &&
            !request_exit(&probe, &exit_game, &exit_ui, &g) &&
            ui_modal.active &&
            ui_modal.request.action == APP_MODAL_JOURNEY_EXIT &&
            ui_modal.request.button_count == 3 &&
            exit_ui.session_open && exit_ui.result == RES_NONE;
        ui_modal_cancel_current();
        (void)store_remove_file(path);
        (void)store_remove_file(backup);
        if (!guarded || !capture_retry_failed || !disk_retry_failed ||
            !preserved || !confirmed) {
          fprintf(stderr, "exit capture/retry/journey regression:"
                  " guard=%d capture=%d disk=%d saved=%d modal=%d\n",
                  guarded, capture_retry_failed, disk_retry_failed,
                  preserved, confirmed);
          app_shutdown(&g); return 1;
        }
      }

      audio_persistence = &settings_persistence;
      audio_gfx = &g;
      audio_game = &game;
      audio_ui = &ui;
      if (!ui_pointer_smoke_check(&g, &ui)) {
        fprintf(stderr, "pointer routing/cancellation regression\n");
        app_shutdown(&g);
        return 1;
      }
      /* The compact More path is unavailable at the default desktop size.
         Exercise its real pause, focus and pointer routing at 360x640 too. */
      int original_w = g.width, original_h = g.height;
      int min_w = 0, min_h = 0;
      SDL_GetWindowMinimumSize(g.win, &min_w, &min_h);
      SDL_SetWindowMinimumSize(g.win, 1, 1);
      SDL_SetWindowSize(g.win, 360, 640);
      SDL_PumpEvents();
      if (!gfx_refresh_metrics(&g) || g.width != 360 || g.height != 640 ||
          !ui_pointer_smoke_check(&g, &ui)) {
        fprintf(stderr, "compact More/paging pointer routing regression\n");
        app_shutdown(&g);
        return 1;
      }
      /* Run the actual mobile layout adapters, renderer and SDL capture on
         host CI too; this does not emulate Android density or TalkBack. */
      UI mobile_saved_ui=ui;
      bool mobile_saved_layout=g.mobile_layout;
      const int shell_sizes[][2]={{360,600},{600,320},{600,360},{800,480}};
      g.mobile_layout=true;
      for (unsigned size=0;size<sizeof(shell_sizes)/sizeof(shell_sizes[0]);++size) {
        SDL_WindowEvent mobile_resize; SDL_zero(mobile_resize);
        mobile_resize.type=SDL_WINDOWEVENT;mobile_resize.windowID=SDL_GetWindowID(g.win);
        mobile_resize.event=SDL_WINDOWEVENT_RESIZED;
        mobile_resize.data1=shell_sizes[size][0];
        mobile_resize.data2=shell_sizes[size][1];
        if (!window_event_changes_surface_metrics(&g,mobile_resize.event) ||
            !app_handle_surface_resize(&g,&ui,&mobile_resize)) {
          app_shutdown(&g);return 1;
        }
        /* Deliver the notification before the output actually changes. */
        SDL_SetWindowSize(g.win,shell_sizes[size][0],shell_sizes[size][1]);
        SDL_PumpEvents();
        if (!app_settle_mobile_surface(&g,&ui) ||
            g.width!=shell_sizes[size][0] || g.height!=shell_sizes[size][1]) {
          fprintf(stderr,"mobile RESIZED surface metrics regression at %dx%d\n",
                  shell_sizes[size][0],shell_sizes[size][1]);
          app_shutdown(&g);return 1;
        }
        for (int mode=MODE_CLASSIC;mode<=MODE_TIME;++mode) {
          ui.mode=(Mode)mode;ui.session_open=true;ui.has_session=true;
          ui.pause_reasons=0;ui.result=RES_NONE;
          if (!ui_pointer_smoke_check(&g,&ui) ||
              !ui_a11y_smoke(&settings_persistence,&game,&ui,&g)) {
            fprintf(stderr,"mobile shell pointer regression at %dx%d mode=%d\n",g.width,g.height,mode);
            app_shutdown(&g);return 1;
          }
          for (int language=0;language<LANG_COUNT;++language)
            for (int dark=0;dark<2;++dark) {
              ui.language=(Language)language;ui.dark_theme=dark!=0;
              const int screens[]={SCR_TITLE,SCR_PLAY,SCR_HELP,SCR_ABOUT,
                                    APP_SCREEN_SETTINGS,APP_SCREEN_GAMES,SCR_END};
              for (unsigned screen=0;screen<sizeof(screens)/sizeof(screens[0]);++screen) {
                ui.screen=screens[screen];ui.pause_reasons=0;
                settings_open=ui.screen==APP_SCREEN_SETTINGS;
                ui.result=ui.screen==SCR_END ? RES_WIN : RES_NONE;
                if (ui.screen==SCR_HELP || ui.screen==SCR_ABOUT) help_scroll_reset();
                app_render_ui(&g,&game,&ui);
                if (ui.screen==SCR_HELP || ui.screen==SCR_ABOUT) {
                  GeometryInfo info;
                  if (!geometry_mobile_info(g.width,g.height,ui.screen==SCR_ABOUT,&info)) {
                    app_shutdown(&g);return 1;
                  }
                  if (help_scroll_max_px>0 && help_scroll_px==0) {
                    PointerTarget target=ui_pointer_resolve(info.down.x+24,info.down.y+24);
                    if (target.action!=137) {app_shutdown(&g);return 1;}
                  }
                  if (ui.screen==SCR_ABOUT) {
                    GeoRect link=info.links[GEOMETRY_ABOUT_LINK_COUNT-1];
                    PointerTarget target=ui_pointer_resolve(link.x+link.w/2,
                                                          link.y+link.h/2);
                    if (target.action!=131+GEOMETRY_ABOUT_LINK_COUNT-1) {
                      app_shutdown(&g);return 1;
                    }
                  }
                }
                SDL_RenderPresent(g.ren);
              }
              ui.screen=SCR_PLAY;ui.result=RES_NONE;ui.pause_reasons=PAUSE_FOCUS;
              app_render_ui(&g,&game,&ui);
              ui.pause_reasons=0;ui.hint_preview_active=true;
              ui.hint_preview.status=HUMAN_HINT_STALLED;
              app_render_ui(&g,&game,&ui);
              SDL_RenderPresent(g.ren);
              ui.hint_preview_active=false;
            }
        }
      }
      ui=mobile_saved_ui;g.mobile_layout=mobile_saved_layout;settings_open=false;
      help_scroll_reset();ui_pointer_cancel();ui_touch_cancel();
      SDL_SetWindowSize(g.win, original_w, original_h);
      SDL_SetWindowMinimumSize(g.win, min_w, min_h);
      SDL_PumpEvents();
      if (!gfx_refresh_metrics(&g) || g.width != original_w ||
          g.height != original_h) {
        fprintf(stderr, "smoke window restore regression\n");
        app_shutdown(&g);
        return 1;
      }
      ui.screen = APP_SCREEN_SETTINGS;
      ui.prev_screen = SCR_PLAY;
      ui.pause_reasons = PAUSE_MODAL;
      ui.auto_remove_peer_notes = false;
      settings_open = true;
      settings_keyboard_focus = SETTINGS_FOCUS_REDUCED_MOTION;

      SDL_Event settings_event;
      memset(&settings_event, 0, sizeof(settings_event));
      settings_event.type = SDL_KEYDOWN;
      settings_event.key.type = SDL_KEYDOWN;
      settings_event.key.keysym.sym = SDLK_TAB;
      settings_event.key.keysym.scancode = SDL_SCANCODE_TAB;
      if (ui_prepare_event(&settings_event) ||
          settings_keyboard_focus != SETTINGS_FOCUS_AUTO_NOTES) {
        fprintf(stderr, "settings Tab focus regression\n");
        app_shutdown(&g);
        return 1;
      }

      settings_event.key.keysym.mod = KMOD_SHIFT;
      if (ui_prepare_event(&settings_event) ||
          settings_keyboard_focus != SETTINGS_FOCUS_REDUCED_MOTION) {
        fprintf(stderr, "settings Shift+Tab focus regression\n");
        app_shutdown(&g);
        return 1;
      }
      settings_event.key.keysym.mod = KMOD_NONE;
      if (ui_prepare_event(&settings_event) ||
          settings_keyboard_focus != SETTINGS_FOCUS_AUTO_NOTES) {
        fprintf(stderr, "settings focus return regression\n");
        app_shutdown(&g);
        return 1;
      }

      settings_event.key.keysym.sym = SDLK_RIGHT;
      settings_event.key.keysym.scancode = SDL_SCANCODE_RIGHT;
      if (ui_prepare_event(&settings_event) ||
          !ui.auto_remove_peer_notes ||
          !settings_persistence.preferences.auto_remove_peer_notes ||
          (settings_persistence.save_policy.dirty_mask &
           SAVE_DIRTY_PREFERENCES) == 0) {
        fprintf(stderr, "settings auto-note enable regression\n");
        app_shutdown(&g);
        return 1;
      }

      settings_event.key.keysym.sym = SDLK_LEFT;
      settings_event.key.keysym.scancode = SDL_SCANCODE_LEFT;
      if (ui_prepare_event(&settings_event) || ui.auto_remove_peer_notes ||
          settings_persistence.preferences.auto_remove_peer_notes) {
        fprintf(stderr, "settings auto-note disable regression\n");
        app_shutdown(&g);
        return 1;
      }

      settings_event.key.keysym.sym = SDLK_SPACE;
      settings_event.key.keysym.scancode = SDL_SCANCODE_SPACE;
      if (ui_prepare_event(&settings_event) || !ui.auto_remove_peer_notes) {
        fprintf(stderr, "settings auto-note activation regression\n");
        app_shutdown(&g);
        return 1;
      }

      SettingsPanelLayout settings_layout = ui_settings_panel_layout(&g);
      const int mobile_settings_sizes[][2]={{360,600},{600,320},{600,360},{800,480}};
      for (unsigned size=0;size<sizeof(mobile_settings_sizes)/sizeof(mobile_settings_sizes[0]);++size) {
        Gfx probe=g;
        probe.width=mobile_settings_sizes[size][0];
        probe.height=mobile_settings_sizes[size][1];
        SettingsPanelLayout mobile=ui_mobile_settings_layout(&probe);
        if (!mobile.card.w) {app_shutdown(&g);return 1;}
        for (int focus=SETTINGS_FOCUS_THEME;focus<SETTINGS_FOCUS_COUNT;++focus) {
          SDL_Rect r=ui_settings_focus_rect(mobile,(SettingsKeyboardFocus)focus);
          if (r.w<48 || r.h<48 ||
              !geometry_rect_in_bounds((GeoRect){r.x,r.y,r.w,r.h},probe.width,probe.height)) {
            fprintf(stderr,"mobile settings SDL focus bounds regression\n");
            app_shutdown(&g);return 1;
          }
        }
      }
      SDL_Rect focus_rect =
          ui_settings_focus_rect(settings_layout, settings_keyboard_focus);
      if (focus_rect.x != settings_layout.auto_notes.x ||
          focus_rect.y != settings_layout.auto_notes.y ||
          focus_rect.w != settings_layout.auto_notes.w ||
          focus_rect.h != settings_layout.auto_notes.h) {
        fprintf(stderr, "settings auto-note focus geometry regression\n");
        app_shutdown(&g);
        return 1;
      }

      memset(&settings_event, 0, sizeof(settings_event));
      settings_event.type = SDL_MOUSEBUTTONDOWN;
      settings_event.button.type = SDL_MOUSEBUTTONDOWN;
      settings_event.button.button = SDL_BUTTON_LEFT;
      settings_event.button.x =
          settings_layout.auto_notes.x + settings_layout.auto_notes.w / 2;
      settings_event.button.y =
          settings_layout.auto_notes.y + settings_layout.auto_notes.h / 2;
      if (ui_prepare_event(&settings_event) || !ui.auto_remove_peer_notes) {
        fprintf(stderr, "settings must not activate on pointer down\n");
        app_shutdown(&g);
        return 1;
      }
      settings_event.type = SDL_MOUSEBUTTONUP;
      settings_event.button.type = SDL_MOUSEBUTTONUP;
      if (ui_prepare_event(&settings_event) || ui.auto_remove_peer_notes ||
          settings_keyboard_focus != SETTINGS_FOCUS_AUTO_NOTES) {
        fprintf(stderr, "settings auto-note pointer regression\n");
        app_shutdown(&g);
        return 1;
      }

      memset(&settings_event, 0, sizeof(settings_event));
      settings_event.type = SDL_KEYDOWN;
      settings_event.key.type = SDL_KEYDOWN;
      settings_event.key.keysym.sym = SDLK_ESCAPE;
      settings_event.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
      if (ui_prepare_event(&settings_event) || settings_open ||
          ui.screen != SCR_PLAY || (ui.pause_reasons & PAUSE_MODAL) != 0) {
        fprintf(stderr, "settings return-to-play regression\n");
        app_shutdown(&g);
        return 1;
      }
      /* SDL owner regression for Restart: no real profile or game mutation. */
      {
        ProfileSlot old_slot=settings_persistence.profile.normal;
        SavePolicy old_policy=settings_persistence.save_policy;
        GameAttemptId old_attempt=settings_persistence.active_attempt_id;
        unsigned old_keep=settings_persistence.keep_pending_mask;
        bool old_capture=settings_persistence.capture_failed;
        bool old_unresolved=settings_persistence.replay_activation_unresolved;
        Screen old_screen=ui.screen;
        bool old_session=ui.session_open;
        bool old_daily=ui.is_daily;
        Result old_result=ui.result;
        unsigned old_pauses=ui.pause_reasons;
        ui.screen=SCR_PLAY;ui.session_open=true;ui.is_daily=false;
        ui.result=RES_NONE;ui.pause_reasons=PAUSE_MANUAL;
        settings_persistence.active_attempt_id=(GameAttemptId){73,74};
        settings_persistence.profile.normal.present=true;
        settings_persistence.profile.normal.retained=false;
        settings_persistence.profile.normal.attempt_id=
            settings_persistence.active_attempt_id;
        settings_persistence.profile.normal.revision=8;
        settings_persistence.profile.normal.value.session.status=SESSION_ACTIVE;
        settings_persistence.keep_pending_mask=0;
        settings_persistence.capture_failed=false;
        settings_persistence.replay_activation_unresolved=false;
        save_policy_init(&settings_persistence.save_policy);
        save_policy_mark(&settings_persistence.save_policy,SAVE_DIRTY_NORMAL,100);
        SDL_Event restart_event; SDL_zero(restart_event);
        restart_event.type=SDL_KEYDOWN;
        restart_event.key.type=SDL_KEYDOWN;
        restart_event.key.keysym.sym=SDLK_RETURN;
        if (!restart_open_save(&settings_persistence,&ui,&g) ||
            ui_modal.request.button_count!=3 || ui_modal.focus!=0 ||
            ui.pause_reasons!=(PAUSE_MANUAL|PAUSE_MODAL) ||
            ui_prepare_event(&restart_event) || ui_modal.active ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MANUAL) {
          fprintf(stderr,"Restart recovery default-Back regression\n");
          app_shutdown(&g);return 1;
        }
        if (!restart_open_save(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Restart recovery reentry regression\n");
          app_shutdown(&g);return 1;
        }
        restart_event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&restart_event);
        restart_event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&restart_event);
        AppModalResult restart_choice={0};
        if (!ui_modal_take_result(&restart_choice) ||
            restart_choice.action!=APP_MODAL_RESTART_SAVE ||
            restart_choice.button!=1 || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_MANUAL) {
          fprintf(stderr,"Restart Retry one-shot regression\n");
          app_shutdown(&g);return 1;
        }
        if (!restart_open_save(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Restart Discard setup regression\n");
          app_shutdown(&g);return 1;
        }
        restart_event.key.keysym.sym=SDLK_TAB;
        restart_event.key.keysym.mod=KMOD_SHIFT;
        (void)ui_prepare_event(&restart_event);
        restart_event.key.keysym.mod=KMOD_NONE;
        restart_event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&restart_event);
        if (!ui_modal_take_result(&restart_choice) ||
            restart_choice.action!=APP_MODAL_RESTART_SAVE ||
            restart_choice.button!=2 || ui.pause_reasons!=PAUSE_MANUAL) {
          fprintf(stderr,"Restart explicit Discard regression\n");
          app_shutdown(&g);return 1;
        }
        if (!restart_open_confirm(&settings_persistence,&ui,&g,true)) {
          fprintf(stderr,"Restart confirm setup regression\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.normal.revision;
        restart_event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&restart_event);
        restart_event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&restart_event);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_MANUAL) {
          fprintf(stderr,"Restart stale revision regression\n");
          app_shutdown(&g);return 1;
        }
        --settings_persistence.profile.normal.revision;
        if (!restart_open_confirm(&settings_persistence,&ui,&g,true)) {
          fprintf(stderr,"Restart confirm cancel setup regression\n");
          app_shutdown(&g);return 1;
        }
        restart_event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&restart_event);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_MANUAL) {
          fprintf(stderr,"Restart confirmation default-Cancel regression\n");
          app_shutdown(&g);return 1;
        }
        if (!restart_open_confirm(&settings_persistence,&ui,&g,true)) {
          fprintf(stderr,"Restart queued confirmation setup regression\n");
          app_shutdown(&g);return 1;
        }
        restart_event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&restart_event);
        restart_event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&restart_event);
        if (!ui_modal_has_pending()) {
          fprintf(stderr,"Restart queued choice setup regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_pause(&ui,PAUSE_FOCUS);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_MANUAL|PAUSE_FOCUS)) {
          fprintf(stderr,"Restart focus cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_resume(&ui,PAUSE_FOCUS);
        save_policy_mark(&settings_persistence.save_policy,
                         SAVE_DIRTY_PREFERENCES,200);
        if (restart_discard_allowed(&settings_persistence,&ui) ||
            !restart_open_save(&settings_persistence,&ui,&g) ||
            ui_modal.request.button_count!=2 ||
            ui_modal.request.destructive_buttons!=0) {
          fprintf(stderr,"Restart unrelated-dirty gate regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_cancel_current();
        settings_persistence.profile.normal=old_slot;
        settings_persistence.save_policy=old_policy;
        settings_persistence.active_attempt_id=old_attempt;
        settings_persistence.keep_pending_mask=old_keep;
        settings_persistence.capture_failed=old_capture;
        settings_persistence.replay_activation_unresolved=old_unresolved;
        ui.screen=old_screen;ui.session_open=old_session;
        ui.is_daily=old_daily;ui.result=old_result;
        ui.pause_reasons=old_pauses;
      }
      /* New uses the SDL owner and the normal hot-slot identity, not
         the active ID (which can be absent while Home is visible). */
      {
        ProfileSlot saved_normal=settings_persistence.profile.normal;
        SavePolicy saved_policy=settings_persistence.save_policy;
        unsigned saved_keep=settings_persistence.keep_pending_mask;
        bool saved_capture=settings_persistence.capture_failed;
        bool saved_replay=settings_persistence.replay_activation_unresolved;
        Screen saved_screen=ui.screen;
        unsigned saved_pauses=ui.pause_reasons;
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME;
        settings_persistence.profile.normal.present=true;
        settings_persistence.profile.normal.retained=false;
        settings_persistence.profile.normal.attempt_id=(GameAttemptId){95,96};
        settings_persistence.profile.normal.revision=7;
        settings_persistence.profile.normal.value.session.status=SESSION_ACTIVE;
        settings_persistence.keep_pending_mask=0;
        settings_persistence.capture_failed=false;
        settings_persistence.replay_activation_unresolved=false;
        save_policy_init(&settings_persistence.save_policy);
        SDL_Event new_key; SDL_zero(new_key);
        new_key.type=SDL_KEYDOWN;new_key.key.type=SDL_KEYDOWN;
        new_key.key.keysym.sym=SDLK_RETURN;
        if (!new_game_open_keep(&settings_persistence,&ui,&g) ||
            ui_modal.focus!=0 || ui_modal.request.button_count!=3 ||
            ui_prepare_event(&new_key) || ui_modal.active ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"New modal default cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        if (!new_game_open_keep(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"New keep modal open regression\n");
          app_shutdown(&g);return 1;
        }
        new_key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&new_key);
        new_key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&new_key);
        AppModalResult new_result={0};
        if (!ui_modal_take_result(&new_result) ||
            new_result.action!=APP_MODAL_NEW_KEEP ||
            new_result.button!=1 || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"New keep choice one-shot regression\n");
          app_shutdown(&g);return 1;
        }
        if (!new_game_open_confirm(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"New bound confirm setup regression\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.normal.revision;
        new_key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&new_key);
        new_key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&new_key);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"New stale normal slot regression\n");
          app_shutdown(&g);return 1;
        }
        --settings_persistence.profile.normal.revision;
        if (!new_game_open_confirm(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"New queued confirm setup regression\n");
          app_shutdown(&g);return 1;
        }
        new_key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&new_key);
        new_key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&new_key);
        if (!ui_modal_has_pending()) {
          fprintf(stderr,"New queued choice setup regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_pause(&ui,PAUSE_FOCUS);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"New background choice cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_resume(&ui,PAUSE_FOCUS);
        save_policy_mark(&settings_persistence.save_policy,
                         SAVE_DIRTY_NORMAL,100);
        if (!new_game_discard_allowed(&settings_persistence) ||
            !new_game_open_save(&settings_persistence,&ui,&g) ||
            ui_modal.request.button_count!=3) {
          fprintf(stderr,"New isolated Discard gate regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_cancel_current();
        save_policy_mark(&settings_persistence.save_policy,
                         SAVE_DIRTY_PREFERENCES,200);
        if (new_game_discard_allowed(&settings_persistence) ||
            !new_game_open_save(&settings_persistence,&ui,&g) ||
            ui_modal.request.button_count!=2) {
          fprintf(stderr,"New cross-domain Discard gate regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_cancel_current();
        if (!new_game_open_generation_retry(&settings_persistence,&ui,&g) ||
            ui_modal.focus!=0) {
          fprintf(stderr,"New generation Retry setup regression\n");
          app_shutdown(&g);return 1;
        }
        new_key.key.keysym.sym=SDLK_RETURN;
        if (ui_prepare_event(&new_key) || ui_modal.active ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"New generation default Cancel regression\n");
          app_shutdown(&g);return 1;
        }
        settings_persistence.profile.normal=saved_normal;
        settings_persistence.save_policy=saved_policy;
        settings_persistence.keep_pending_mask=saved_keep;
        settings_persistence.capture_failed=saved_capture;
        settings_persistence.replay_activation_unresolved=saved_replay;
        ui.screen=saved_screen;ui.pause_reasons=saved_pauses;
      }
      /* Native SDL Daily modal events against a disposable in-memory slot. */
      {
        ProfileSlot before_slot=settings_persistence.profile.daily;
        HomeDailyIntent before_intent=home_daily_intent;
        Screen before_screen=ui.screen;
        unsigned before_pause=ui.pause_reasons;
        int y=0,m=0,d=0;
        if (!local_date(&y,&m,&d)) {
          fprintf(stderr,"Daily smoke date missing\n");
          app_shutdown(&g);return 1;
        }
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME;
        settings_persistence.profile.daily.present=true;
        settings_persistence.profile.daily.attempt_id=(GameAttemptId){51,52};
        settings_persistence.profile.daily.revision=4;
        home_daily_intent=home_daily_capture_intent(&settings_persistence,y,m,d);
        AppModalRequest request={
            .kind=APP_MODAL_CONFIRM,.action=APP_MODAL_DAILY,
            .binding=ui_modal_daily_binding(&settings_persistence,&ui),
            .title=T_DAILY_CHOOSE_TITLE,.body=T_DAILY_CHOOSE_PROMPT,
            .buttons={T_CANCEL,T_DAILY_OLDER,T_DAILY_TODAY},
            .button_count=3};
        SDL_Event event; SDL_zero(event);
        event.type=SDL_KEYDOWN;event.key.type=SDL_KEYDOWN;
        event.key.keysym.sym=SDLK_RETURN;
        if (!home_daily_intent_valid(&settings_persistence,&ui) ||
            !ui_modal_open_request(&g,&ui,&request) ||
            ui_prepare_event(&event) || ui_modal.active ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily SDL default Cancel failed\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&request)) {
          fprintf(stderr,"Daily SDL choice reopen failed\n");
          app_shutdown(&g);return 1;
        }
        event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&event);
        event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&event);
        AppModalResult choice={0};
        if (!ui_modal_take_result(&choice) ||
            choice.action!=APP_MODAL_DAILY || choice.button!=1 ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily SDL older one-shot failed\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&request)) {
          fprintf(stderr,"Daily SDL stale setup failed\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.daily.revision;
        event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&event);
        event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&event);
        if (ui_modal.active || ui_modal_has_pending() ||
            home_daily_intent_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily SDL stale revision accepted\n");
          app_shutdown(&g);return 1;
        }
        --settings_persistence.profile.daily.revision;
        ++home_daily_intent.day;
        if (home_daily_intent_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily SDL changed date accepted\n");
          app_shutdown(&g);return 1;
        }
        --home_daily_intent.day;
        if (!home_daily_open_checkpoint(&settings_persistence,&ui,&g) ||
            ui_modal.focus!=0 || ui_modal.request.button_count!=2 ||
            ui_modal.request.destructive_buttons!=0) {
          fprintf(stderr,"Daily SDL checkpoint setup failed\n");
          app_shutdown(&g);return 1;
        }
        event.key.keysym.sym=SDLK_RETURN;
        if (ui_prepare_event(&event) || ui_modal.active ||
            ui_modal_has_pending() || ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily SDL checkpoint Back failed\n");
          app_shutdown(&g);return 1;
        }
        if (!home_daily_open_checkpoint(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Daily SDL Retry setup failed\n");
          app_shutdown(&g);return 1;
        }
        event.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&event);
        event.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&event);
        if (!ui_modal_has_pending()) {
          fprintf(stderr,"Daily SDL Retry selection failed\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_pause(&ui,PAUSE_FOCUS);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily SDL focus cancellation failed\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_resume(&ui,PAUSE_FOCUS);
        settings_persistence.profile.daily=before_slot;
        home_daily_intent=before_intent;
        ui.screen=before_screen;ui.pause_reasons=before_pause;
      }
      /* Daily prior-copy recovery stays bound to its selected archive and
         hot pointer. Synthetic modal events never write any game files. */
      {
        HomeDailyRecovery saved_recovery=home_daily_recovery;
        ProfileSlot saved_daily=settings_persistence.profile.daily;
        bool saved_enabled=settings_persistence.enabled;
        bool saved_replay=settings_persistence.replay_activation_unresolved;
        Screen saved_screen=ui.screen;
        unsigned saved_pauses=ui.pause_reasons;
        int y=0,m=0,d=0;
        if (!local_date(&y,&m,&d)) {
          fprintf(stderr,"Daily recovery smoke date unavailable\n");
          app_shutdown(&g);return 1;
        }
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME;
        settings_persistence.enabled=true;
        settings_persistence.replay_activation_unresolved=false;
        settings_persistence.profile.daily.present=true;
        settings_persistence.profile.daily.attempt_id=(GameAttemptId){61,62};
        settings_persistence.profile.daily.revision=14;
        home_daily_recovery=(HomeDailyRecovery){0};
        home_daily_recovery.active=true;
        home_daily_recovery.hot_present=true;
        home_daily_recovery.hot_id=settings_persistence.profile.daily.attempt_id;
        home_daily_recovery.hot_revision=14;
        home_daily_recovery.entry.id=(GameAttemptId){63,64};
        home_daily_recovery.entry.revision=7;
        home_daily_recovery.entry.status=STORE_CORRUPT;
        home_daily_recovery.entry.previous_status=STORE_OK;
        home_daily_recovery.year=y;
        home_daily_recovery.month=m;
        home_daily_recovery.day=d;
        AppModalRequest request={
            .kind=APP_MODAL_CONFIRM,
            .action=APP_MODAL_DAILY_RECOVER_PREVIOUS,
            .binding=home_daily_recovery_modal_binding(
                &settings_persistence,&ui),
            .title=T_DAILY,.body=T_DAILY_RECOVER_PREVIOUS,
            .buttons={T_CANCEL,T_RECOVER},.button_count=2,
            .destructive_buttons=2u};
        SDL_Event key; SDL_zero(key);
        key.type=SDL_KEYDOWN;key.key.type=SDL_KEYDOWN;
        key.key.keysym.sym=SDLK_RETURN;
        if (!home_daily_recovery_valid(&settings_persistence,&ui) ||
            !ui_modal_open_request(&g,&ui,&request) ||
            ui_modal.focus!=0 || ui_prepare_event(&key) ||
            ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily recovery default-Cancel regression\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&request)) {
          fprintf(stderr,"Daily recovery choice setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        AppModalResult recovery_choice={0};
        if (!ui_modal_take_result(&recovery_choice) ||
            recovery_choice.action!=APP_MODAL_DAILY_RECOVER_PREVIOUS ||
            recovery_choice.button!=1 || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily recovery explicit choice regression\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&request)) {
          fprintf(stderr,"Daily recovery stale setup regression\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.daily.revision;
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        if (!ui_modal_take_result(&recovery_choice) ||
            home_daily_recovery_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily recovery stale hot-slot regression\n");
          app_shutdown(&g);return 1;
        }
        home_daily_recover_confirmed(
            &settings_persistence,&game,&ui,&g,&recovery_choice);
        if (home_daily_recovery.active) {
          fprintf(stderr,"Daily recovery stale action retained\n");
          app_shutdown(&g);return 1;
        }
        --settings_persistence.profile.daily.revision;
        home_daily_recovery.active=true;
        ++home_daily_recovery.day;
        if (home_daily_recovery_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily recovery changed date accepted\n");
          app_shutdown(&g);return 1;
        }
        --home_daily_recovery.day;
        request.binding=home_daily_recovery_modal_binding(
            &settings_persistence,&ui);
        if (!ui_modal_open_request(&g,&ui,&request)) {
          fprintf(stderr,"Daily recovery focus setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        if (!ui_modal_has_pending()) {
          fprintf(stderr,"Daily recovery pending choice regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_pause(&ui,PAUSE_FOCUS);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily recovery focus invalidation regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_resume(&ui,PAUSE_FOCUS);
        home_daily_recovery=saved_recovery;
        settings_persistence.profile.daily=saved_daily;
        settings_persistence.enabled=saved_enabled;
        settings_persistence.replay_activation_unresolved=saved_replay;
        ui.screen=saved_screen;ui.pause_reasons=saved_pauses;
      }
      /* Home Daily rollover retry uses the real SDL event owner. The old
         slot is synthetic: no archive/profile writes occur in this smoke. */
      {
        HomeDailyRollover saved_rollover=home_daily_rollover;
        ProfileSlot saved_daily=settings_persistence.profile.daily;
        bool saved_enabled=settings_persistence.enabled;
        bool saved_replay=settings_persistence.replay_activation_unresolved;
        Screen saved_screen=ui.screen;
        unsigned saved_pauses=ui.pause_reasons;
        int y=0,m=0,d=0;
        if (!local_date(&y,&m,&d)) {
          fprintf(stderr,"Daily rollover smoke date unavailable\n");
          app_shutdown(&g);return 1;
        }
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME;
        settings_persistence.enabled=true;
        settings_persistence.replay_activation_unresolved=false;
        settings_persistence.profile.daily.present=true;
        settings_persistence.profile.daily.retained=false;
        settings_persistence.profile.daily.attempt_id=(GameAttemptId){71,72};
        settings_persistence.profile.daily.revision=8;
        home_daily_rollover=(HomeDailyRollover){0};
        home_daily_rollover.active=true;
        home_daily_rollover.slot_present=true;
        home_daily_rollover.slot_id=(GameAttemptId){71,72};
        home_daily_rollover.revision=8;
        home_daily_rollover.year=y;
        home_daily_rollover.month=m;
        home_daily_rollover.day=d;
        AppModalRequest retry_request={
            .kind=APP_MODAL_RECOVERY,
            .action=APP_MODAL_DAILY_ROLLOVER_RETRY,
            .binding=ui_modal_daily_binding(&settings_persistence,&ui),
            .title=T_UNSAVED_TITLE,.body=T_DAILY_SAVE_RETRY_PROMPT,
            .buttons={T_BACK,T_RETRY_SAVE},.button_count=2};
        SDL_Event key; SDL_zero(key);
        key.type=SDL_KEYDOWN;key.key.type=SDL_KEYDOWN;
        key.key.keysym.sym=SDLK_RETURN;
        if (!home_daily_rollover_valid(&settings_persistence,&ui) ||
            !ui_modal_open_request(&g,&ui,&retry_request) ||
            ui_modal.focus!=0 || ui_prepare_event(&key) ||
            ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily rollover default Back regression\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&retry_request)) {
          fprintf(stderr,"Daily rollover Retry setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        AppModalResult retry_choice={0};
        if (!ui_modal_take_result(&retry_choice) ||
            retry_choice.action!=APP_MODAL_DAILY_ROLLOVER_RETRY ||
            retry_choice.button!=1 || ui_modal_has_pending() ||
            ui.pause_reasons!=PAUSE_HOME) {
          fprintf(stderr,"Daily rollover Retry one-shot regression\n");
          app_shutdown(&g);return 1;
        }
        if (!ui_modal_open_request(&g,&ui,&retry_request)) {
          fprintf(stderr,"Daily rollover stale setup regression\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.daily.revision;
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        if (ui_modal.active || ui_modal_has_pending() ||
            home_daily_rollover_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily rollover stale revision accepted\n");
          app_shutdown(&g);return 1;
        }
        settings_persistence.profile.daily.retained=true;
        if (!home_daily_rollover_refresh_after_write(&settings_persistence) ||
            !home_daily_rollover_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily rollover own retention revision rejected\n");
          app_shutdown(&g);return 1;
        }
        --settings_persistence.profile.daily.revision;
        if (home_daily_rollover_refresh_after_write(&settings_persistence)) {
          fprintf(stderr,"Daily rollover revision rollback accepted\n");
          app_shutdown(&g);return 1;
        }
        ++settings_persistence.profile.daily.revision;
        ++home_daily_rollover.day;
        if (home_daily_rollover_valid(&settings_persistence,&ui)) {
          fprintf(stderr,"Daily rollover changed date accepted\n");
          app_shutdown(&g);return 1;
        }
        --home_daily_rollover.day;
        retry_request.binding=ui_modal_daily_binding(
            &settings_persistence,&ui);
        if (!ui_modal_open_request(&g,&ui,&retry_request)) {
          fprintf(stderr,"Daily rollover focus setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;
        (void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        if (!ui_modal_has_pending()) {
          fprintf(stderr,"Daily rollover queued Retry regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_pause(&ui,PAUSE_FOCUS);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily rollover background cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        (void)clock_resume(&ui,PAUSE_FOCUS);
        home_daily_rollover=saved_rollover;
        settings_persistence.profile.daily=saved_daily;
        settings_persistence.enabled=saved_enabled;
        settings_persistence.replay_activation_unresolved=saved_replay;
        ui.screen=saved_screen;ui.pause_reasons=saved_pauses;
      }
      /* Daily Retry uses the real SDL owner; this fixture never writes disk. */
      {
        GamesDailyActivation saved_activation=games_daily_activation;
        bool old_guard=settings_persistence.daily_activation_unresolved;
        Screen old_screen=ui.screen;
        unsigned old_pauses=ui.pause_reasons;
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME|PAUSE_FOCUS;
        games_daily_activation=(GamesDailyActivation){0};
        games_daily_activation.active=true;
        games_daily_activation.previous=settings_persistence.profile;
        if (!games_daily_activation_offer(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Daily activation modal setup regression\n");
          app_shutdown(&g);return 1;
        }
        SDL_Event key; SDL_zero(key);key.type=SDL_KEYDOWN;key.key.type=SDL_KEYDOWN;
        key.key.keysym.sym=SDLK_RETURN;
        (void)ui_prepare_event(&key);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily activation default Back regression\n");
          app_shutdown(&g);return 1;
        }
        if (!games_daily_activation_offer(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Daily activation Retry setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        AppModalResult choice={0};
        if (!ui_modal_take_result(&choice) ||
            choice.action!=APP_MODAL_DAILY_ACTIVATE_RETRY || choice.button!=1 ||
            ui_modal_take_result(&choice) ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily activation one-shot Retry regression\n");
          app_shutdown(&g);return 1;
        }
        /* A changed generation must prevent even entry to the writer. */
        ui_modal_invalidate();
        games_daily_activation_dispatch(&settings_persistence,&game,&ui,&g,&choice);
        if (ui.screen!=SCR_TITLE || ui_modal.active || ui_modal_has_pending()) {
          fprintf(stderr,"Daily activation stale continuation regression\n");
          app_shutdown(&g);return 1;
        }
        if (!games_daily_activation_offer(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Daily activation focus setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        ui_modal_invalidate();
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Daily activation queued focus cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        settings_persistence.daily_activation_unresolved=true;
        if (!persistence_activation_blocked(&settings_persistence) ||
            persistence_flush(&settings_persistence) ||
            persistence_retry_current(&settings_persistence,&game,&ui) ||
            games_browser_daily_flush_verified(&settings_persistence) ||
            games_browser_save_hot(&settings_persistence,true) ||
            games_browser_commit_profile(&settings_persistence,&game,&ui,
                &g,true,&settings_persistence.profile,true) ||
            new_game_discard_allowed(&settings_persistence)) {
          fprintf(stderr,"Daily unresolved activation writer guard regression\n");
          app_shutdown(&g);return 1;
        }
        settings_persistence.daily_activation_unresolved=old_guard;
        games_daily_activation=saved_activation;
        ui.screen=old_screen;ui.pause_reasons=old_pauses;
      }
      /* Load gates use actual SDL dispatch with synthetic rows. No saved
         record is modified by these identity/cancellation checks. */
      {
        GamesBrowser saved_browser=games_browser;
        GamesLoadGate saved_gate=games_load_gate;
        GamesLoadActivation saved_activation=games_load_activation;
        bool saved_load_guard=settings_persistence.load_activation_unresolved;
        ProfileSlot saved_normal=settings_persistence.profile.normal;
        SavePolicy saved_policy=settings_persistence.save_policy;
        bool saved_enabled=settings_persistence.enabled;
        bool saved_capture=settings_persistence.capture_failed;
        bool saved_replay=settings_persistence.replay_activation_unresolved;
        bool saved_daily=settings_persistence.daily_activation_unresolved;
        unsigned saved_keep=settings_persistence.keep_pending_mask;
        Screen saved_screen=ui.screen;unsigned saved_pauses=ui.pause_reasons;
        games_browser=(GamesBrowser){0};
        games_browser.rows=calloc(2,sizeof(*games_browser.rows));
        if (!games_browser.rows) { app_shutdown(&g);return 1; }
        games_browser.count=games_browser.capacity=2;
        for (size_t i=0;i<2;++i) {
          games_browser.rows[i].entry.id=(GameAttemptId){61,62+i};
          games_browser.rows[i].entry.revision=8;
          games_browser.rows[i].entry.status=STORE_OK;
          games_browser.rows[i].entry.kind=GAME_RECORD_EXACT;
          games_browser.rows[i].entry.result.status=SESSION_ACTIVE;
        }
        ui.screen=APP_SCREEN_GAMES;ui.pause_reasons=PAUSE_MODAL|PAUSE_FOCUS;
        settings_persistence.enabled=true;
        settings_persistence.capture_failed=false;
        settings_persistence.replay_activation_unresolved=false;
        settings_persistence.daily_activation_unresolved=false;
        settings_persistence.keep_pending_mask=0;
        ProfileSlot *departing=&settings_persistence.profile.normal;
        *departing=(ProfileSlot){0};departing->present=true;
        departing->attempt_id=(GameAttemptId){71,72};departing->revision=7;
        departing->value.session.status=SESSION_ACTIVE;
        save_policy_init(&settings_persistence.save_policy);
        save_policy_mark(&settings_persistence.save_policy,SAVE_DIRTY_NORMAL,now_ms());
        save_policy_record_result(&settings_persistence.save_policy,STORE_IO_ERROR,now_ms());
        AppModalBinding selected;
        if (!games_browser_modal_binding(&settings_persistence,&ui,&selected) ||
            !games_browser_load_discard_allowed(&settings_persistence,false,selected)) {
          fprintf(stderr,"Load scoped Discard setup regression\n");
          app_shutdown(&g);return 1;
        }
        departing->attempt_id=(GameAttemptId){selected.key_hi,selected.key_lo};
        if (games_browser_load_discard_allowed(&settings_persistence,false,selected)) {
          fprintf(stderr,"Load same-attempt Discard accepted\n");
          app_shutdown(&g);return 1;
        }
        departing->attempt_id=(GameAttemptId){71,72};
        save_policy_mark(&settings_persistence.save_policy,SAVE_DIRTY_PREFERENCES,now_ms());
        if (games_browser_load_discard_allowed(&settings_persistence,false,selected)) {
          fprintf(stderr,"Load unrelated dirty domain discarded\n");
          app_shutdown(&g);return 1;
        }
        const AppModalAction stages[]={APP_MODAL_LOAD_CHECKPOINT,
            APP_MODAL_LOAD_KEEP,APP_MODAL_LOAD_RETAIN_RETRY};
        SDL_Event key; SDL_zero(key);key.type=SDL_KEYDOWN;key.key.type=SDL_KEYDOWN;
        for (size_t i=0;i<sizeof(stages)/sizeof(stages[0]);++i) {
          (void)games_browser_modal_binding(&settings_persistence,&ui,&selected);
          if (!games_browser_load_offer(&settings_persistence,&ui,&g,
                                         selected,false,stages[i])) {
            fprintf(stderr,"Load modal stage setup regression\n");
            app_shutdown(&g);return 1;
          }
          key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
          if (ui_modal.active || ui_modal_has_pending() ||
              ui.pause_reasons!=(PAUSE_MODAL|PAUSE_FOCUS)) {
            fprintf(stderr,"Load safe default cancellation regression\n");
            app_shutdown(&g);return 1;
          }
          if (!games_browser_load_offer(&settings_persistence,&ui,&g,
                                         selected,false,stages[i])) {
            app_shutdown(&g);return 1;
          }
          key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
          key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
          AppModalResult choice={0};
          if (!ui_modal_take_result(&choice) || choice.action!=stages[i] ||
              choice.button!=1 || ui_modal_take_result(&choice)) {
            fprintf(stderr,"Load explicit one-shot selection regression\n");
            app_shutdown(&g);return 1;
          }
          ++departing->revision;
          if (games_browser_load_chosen(&settings_persistence,&game,&ui,&g,&choice) ||
              games_load_gate.action!=APP_MODAL_ACTION_NONE) {
            fprintf(stderr,"Load stale departing revision accepted\n");
            app_shutdown(&g);return 1;
          }
          --departing->revision;
          if (!games_browser_load_offer(&settings_persistence,&ui,&g,
                                         selected,false,stages[i])) {
            app_shutdown(&g);return 1;
          }
          games_browser.selected=1;
          key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
          key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
          if (ui_modal.active || ui_modal_has_pending()) {
            fprintf(stderr,"Load changed selected record accepted\n");
            app_shutdown(&g);return 1;
          }
          games_browser.selected=0;
          if (!games_browser_load_offer(&settings_persistence,&ui,&g,
                                         selected,false,stages[i])) {
            app_shutdown(&g);return 1;
          }
          key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
          key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
          ui_modal_invalidate();
          if (ui_modal.active || ui_modal_has_pending() ||
              ui.pause_reasons!=(PAUSE_MODAL|PAUSE_FOCUS)) {
            fprintf(stderr,"Load queued focus cancellation regression\n");
            app_shutdown(&g);return 1;
          }
        }
        (void)games_browser_modal_binding(&settings_persistence,&ui,&selected);
        games_load_activation=(GamesLoadActivation){.prepared=true,.binding=selected};
        if (!games_browser_load_activation_offer(&settings_persistence,&ui,&g)) {
          fprintf(stderr,"Load activation modal setup regression\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_MODAL|PAUSE_FOCUS)) {
          fprintf(stderr,"Load activation safe Back regression\n");
          app_shutdown(&g);return 1;
        }
        if (!games_browser_load_activation_offer(&settings_persistence,&ui,&g)) {
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        AppModalResult activation_choice={0};
        if (!ui_modal_take_result(&activation_choice) ||
            activation_choice.action!=APP_MODAL_LOAD_ACTIVATE_RETRY ||
            activation_choice.button!=1 || ui_modal_has_pending()) {
          fprintf(stderr,"Load activation explicit Retry regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_invalidate();
        games_browser_load_activation_dispatch(&settings_persistence,&game,
                                                 &ui,&g,&activation_choice);
        if (ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_MODAL|PAUSE_FOCUS)) {
          fprintf(stderr,"Load activation stale generation regression\n");
          app_shutdown(&g);return 1;
        }
        settings_persistence.load_activation_unresolved=true;
        games_load_activation.prepared=false; /* Retry must not touch storage. */
        if (persistence_flush(&settings_persistence) ||
            persistence_retry_current(&settings_persistence,&game,&ui) ||
            games_browser_save_hot(&settings_persistence,false) ||
            games_browser_daily_flush_verified(&settings_persistence) ||
            new_game_discard_allowed(&settings_persistence) ||
            !ui_modal_open_exit(&settings_persistence,&ui,&g) ||
            ui_modal.request.button_count!=2 ||
            ui_modal.request.destructive_buttons!=0) {
          fprintf(stderr,"Load unresolved activation write/Discard regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_cancel_current();
        games_load_activation=saved_activation;
        settings_persistence.load_activation_unresolved=saved_load_guard;
        free(games_browser.rows);games_browser=saved_browser;
        games_load_gate=saved_gate;
        settings_persistence.profile.normal=saved_normal;
        settings_persistence.save_policy=saved_policy;
        settings_persistence.enabled=saved_enabled;
        settings_persistence.capture_failed=saved_capture;
        settings_persistence.replay_activation_unresolved=saved_replay;
        settings_persistence.daily_activation_unresolved=saved_daily;
        settings_persistence.keep_pending_mask=saved_keep;
        ui.screen=saved_screen;ui.pause_reasons=saved_pauses;
      }
      /* Startup consent runs through the same SDL owner. The disabled
         persistence probe has no paths; this smoke never recovers disk data. */
      {
        StartupRecovery saved_startup=startup_recovery;
        bool saved_active=startup_recovery_active;
        bool saved_loading=startup_loading_active;
        bool saved_enabled=settings_persistence.enabled;
        StoreStatus saved_status=settings_persistence.profile_status;
        StoreLockStatus saved_lock=settings_persistence.lock_status;
        Screen saved_screen=ui.screen;unsigned saved_pauses=ui.pause_reasons;
        ui.screen=SCR_TITLE;ui.pause_reasons=PAUSE_HOME|PAUSE_FOCUS;
        settings_persistence.enabled=false;
        settings_persistence.profile_status=STORE_IO_ERROR;
        settings_persistence.lock_status=STORE_LOCK_BUSY;
        startup_loading_active=true;
        SDL_Event loading_key; SDL_zero(loading_key);
        loading_key.type=SDL_KEYDOWN;loading_key.key.type=SDL_KEYDOWN;
        loading_key.key.keysym.sym=SDLK_n;
        if (ui_prepare_event(&loading_key)) {
          fprintf(stderr,"Startup loading input leakage regression\n");
          app_shutdown(&g);return 1;
        }
        loading_key.key.keysym.sym=SDLK_ESCAPE;
        if (!ui_prepare_event(&loading_key)) {
          fprintf(stderr,"Startup loading safe Back regression\n");
          app_shutdown(&g);return 1;
        }
        SDL_FlushEvent(SDL_WINDOWEVENT);SDL_FlushEvent(SDL_KEYDOWN);
        SDL_Event loading_window; SDL_zero(loading_window);
        loading_window.type=SDL_WINDOWEVENT;
        loading_window.window.windowID=SDL_GetWindowID(g.win);
        loading_window.window.event=SDL_WINDOWEVENT_FOCUS_LOST;
        Persistence loading_probe={0};
        loading_probe.startup_stage=PERSISTENCE_STARTUP_LOAD;
        if (SDL_PushEvent(&loading_window)!=1 ||
            persistence_startup_step(&loading_probe,startup_storage_continue,&g) ||
            loading_probe.startup_stage!=PERSISTENCE_STARTUP_LOAD ||
            loading_probe.enabled || !SDL_HasEvent(SDL_WINDOWEVENT)) {
          fprintf(stderr,"Startup loading queued-context cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        if (SDL_PeepEvents(&loading_window,1,SDL_GETEVENT,
                          SDL_WINDOWEVENT,SDL_WINDOWEVENT)!=1) {
          app_shutdown(&g);return 1;
        }
        app_suspended=true;
        if (persistence_startup_step(&loading_probe,startup_storage_continue,&g) ||
            loading_probe.startup_stage!=PERSISTENCE_STARTUP_LOAD) {
          fprintf(stderr,"Startup loading background work regression\n");
          app_shutdown(&g);return 1;
        }
        app_suspended=false;
        startup_loading_active=saved_loading;
        Persistence restore_probe={0};
        ProfileData restore_snapshot;
        profile_defaults(&restore_snapshot);
        restore_snapshot.preferences.language=LANG_CA;
        restore_probe.enabled=true; /* Queueing must revoke write access. */
        restore_probe.active_attempt_id=(GameAttemptId){1,2};
        restore_probe.load_activation_unresolved=true;
        persistence_queue_restored(&restore_probe,&restore_snapshot);
        if (restore_probe.enabled ||
            restore_probe.startup_stage!=PERSISTENCE_STARTUP_LOAD ||
            restore_probe.profile_status!=STORE_OK ||
            game_attempt_id_valid(restore_probe.active_attempt_id) ||
            restore_probe.load_activation_unresolved ||
            !profile_encoded_equal(&restore_probe.profile,&restore_snapshot)) {
          fprintf(stderr,"Startup restored profile publication gate regression\n");
          app_shutdown(&g);return 1;
        }
        startup_recovery_begin(&settings_persistence,&ui,&g);
        if (!startup_recovery_active || !startup_recovery.fatal ||
            !ui_modal.active || ui_modal.focus!=0) {
          fprintf(stderr,"Startup locked-profile modal regression\n");
          app_shutdown(&g);return 1;
        }
        SDL_Event key; SDL_zero(key);key.type=SDL_KEYDOWN;key.key.type=SDL_KEYDOWN;
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        if (startup_recovery_poll(&settings_persistence,&ui,&g) ||
            ui_modal.active || ui_modal_has_pending() ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS)) {
          fprintf(stderr,"Startup safe Quit regression\n");
          app_shutdown(&g);return 1;
        }
        startup_recovery=(StartupRecovery){.previous=true};
        if (!startup_recovery_open(&settings_persistence,&ui,&g)) {
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_TAB;(void)ui_prepare_event(&key);
        key.key.keysym.sym=SDLK_RETURN;(void)ui_prepare_event(&key);
        AppModalResult recovery_choice={0};
        if (!ui_modal_take_result(&recovery_choice) ||
            recovery_choice.action!=APP_MODAL_RECOVER_PROFILE ||
            recovery_choice.button!=1 || ui_modal_has_pending()) {
          fprintf(stderr,"Startup explicit one-shot Recover regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_invalidate();
        startup_recovery_dispatch(&settings_persistence,&ui,&g,&recovery_choice);
        if (settings_persistence.enabled || ui_modal.active ||
            ui_modal_has_pending()) {
          fprintf(stderr,"Startup stale Recover accepted\n");
          app_shutdown(&g);return 1;
        }
        key.key.keysym.sym=SDLK_n;
        if (ui_prepare_event(&key) || ui.screen!=SCR_TITLE ||
            settings_persistence.enabled) {
          fprintf(stderr,"Startup Home input leaked through canceled consent\n");
          app_shutdown(&g);return 1;
        }
        bool saved_ready=g.renderer_ready;
        g.renderer_ready=false;
        if (!startup_recovery_poll(&settings_persistence,&ui,&g) || ui_modal.active) {
          fprintf(stderr,"Startup unavailable renderer recovery regression\n");
          app_shutdown(&g);return 1;
        }
        g.renderer_ready=saved_ready;
        if (!startup_recovery_poll(&settings_persistence,&ui,&g) ||
            !ui_modal.active || ui_modal.focus!=0 ||
            ui.pause_reasons!=(PAUSE_HOME|PAUSE_FOCUS|PAUSE_MODAL)) {
          fprintf(stderr,"Startup lifecycle consent reopening regression\n");
          app_shutdown(&g);return 1;
        }
        ui_modal_cancel_current();
        startup_recovery=saved_startup;startup_recovery_active=saved_active;
        settings_persistence.enabled=saved_enabled;
        settings_persistence.profile_status=saved_status;
        settings_persistence.lock_status=saved_lock;
        ui.screen=saved_screen;ui.pause_reasons=saved_pauses;
      }
      /* Generation peeks context events without swallowing the main owner's
         focus/checkpoint/renderer work. All events here are synthetic. */
      {
        UI saved_ui=ui;
        Game previous=game;
        GameAttemptId saved_attempt=settings_persistence.active_attempt_id;
        uint64_t normal_revision=settings_persistence.profile.normal.revision;
        uint64_t daily_revision=settings_persistence.profile.daily.revision;
        ui.screen=SCR_PLAY;ui.session_open=true;ui.result=RES_NONE;
        ui.pause_reasons=PAUSE_MANUAL;ui.generation_attempt=7;
        SDL_FlushEvent(SDL_WINDOWEVENT); /* Isolated smoke setup noise. */
        SDL_FlushEvents(SDL_KEYDOWN,SDL_KEYUP);
        const Uint8 changes[]={SDL_WINDOWEVENT_FOCUS_LOST,SDL_WINDOWEVENT_HIDDEN,
            SDL_WINDOWEVENT_MINIMIZED,SDL_WINDOWEVENT_SIZE_CHANGED,
            SDL_WINDOWEVENT_DISPLAY_CHANGED};
        for (size_t i=0;i<sizeof(changes)/sizeof(changes[0]);++i) {
          SDL_Event queued; SDL_zero(queued);queued.type=SDL_WINDOWEVENT;
          queued.window.type=SDL_WINDOWEVENT;
          queued.window.windowID=SDL_GetWindowID(g.win);
          queued.window.event=changes[i];queued.window.data1=140;
          GenerationUiContext context={&g,&game,&ui,0};
          if (SDL_PushEvent(&queued)!=1 || generation_ui_continue(&context,0,4) ||
              context.rendered_attempt!=0 || ui.generation_attempt!=7 ||
              ui.pause_reasons!=PAUSE_MANUAL || memcmp(&game,&previous,sizeof(game))) {
            fprintf(stderr,"Generation queued context cancellation regression\n");
            app_shutdown(&g);return 1;
          }
          SDL_Event retained; SDL_zero(retained);
          if (SDL_PeepEvents(&retained,1,SDL_GETEVENT,SDL_WINDOWEVENT,
                              SDL_WINDOWEVENT)!=1 ||
              retained.window.event!=changes[i] || retained.window.data1!=140) {
            fprintf(stderr,"Generation swallowed owner window event\n");
            app_shutdown(&g);return 1;
          }
        }
        const Uint32 resets[]={SDL_RENDER_DEVICE_RESET,SDL_RENDER_TARGETS_RESET};
        for (size_t i=0;i<sizeof(resets)/sizeof(resets[0]);++i) {
          SDL_Event queued; SDL_zero(queued);queued.type=resets[i];
          GenerationUiContext context={&g,&game,&ui,0};
          if (SDL_PushEvent(&queued)!=1 || generation_ui_continue(&context,0,4) ||
              context.rendered_attempt || !g.renderer_ready) {
            fprintf(stderr,"Generation rendered across queued renderer reset\n");
            app_shutdown(&g);return 1;
          }
          if (SDL_PeepEvents(&queued,1,SDL_GETEVENT,resets[i],resets[i])!=1) {
            fprintf(stderr,"Generation consumed renderer reset\n");
            app_shutdown(&g);return 1;
          }
        }
        SDL_Event back; SDL_zero(back);back.type=SDL_KEYDOWN;back.key.type=SDL_KEYDOWN;
        back.key.keysym.sym=SDLK_AC_BACK;
        GenerationUiContext context={&g,&game,&ui,0};
        if (SDL_PushEvent(&back)!=1 || generation_ui_continue(&context,0,4) ||
            context.rendered_attempt ||
            SDL_PeepEvents(&back,1,SDL_GETEVENT,SDL_KEYDOWN,SDL_KEYDOWN)!=1) {
          fprintf(stderr,"Generation queued Back cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        SDL_Event other; SDL_zero(other);other.type=SDL_WINDOWEVENT;other.window.type=SDL_WINDOWEVENT;
        other.window.windowID=SDL_GetWindowID(g.win)+1;
        other.window.event=SDL_WINDOWEVENT_FOCUS_LOST;
        context=(GenerationUiContext){&g,&game,&ui,1};
        if (SDL_PushEvent(&other)!=1 || !generation_ui_continue(&context,0,4) ||
            SDL_PeepEvents(&other,1,SDL_GETEVENT,SDL_WINDOWEVENT,SDL_WINDOWEVENT)!=1) {
          fprintf(stderr,"Generation unrelated window cancellation regression\n");
          app_shutdown(&g);return 1;
        }
        if (!game_attempt_id_equal(saved_attempt,settings_persistence.active_attempt_id) ||
            normal_revision!=settings_persistence.profile.normal.revision ||
            daily_revision!=settings_persistence.profile.daily.revision ||
            memcmp(&game,&previous,sizeof(game))) {
          fprintf(stderr,"Generation cancellation mutated live identity or progress\n");
          app_shutdown(&g);return 1;
        }
        ui=saved_ui;
        app_tick(&g,&game,&ui);
      }
      /* Real SDL event preparation/dispatch, without writing any profile.
         Default Enter cancels; Retry and Discard need deliberate selection. */
      ui.screen = SCR_PLAY;
      ui.session_open = true;
      ui.pause_reasons = 0;
      AppModalRequest test_modal = {
          .kind = APP_MODAL_RECOVERY, .action = APP_MODAL_EXIT,
          .binding = ui_modal_current_binding(&settings_persistence, &ui),
          .title = T_UNSAVED_TITLE, .body = T_UNSAVED_EXIT,
          .buttons = {T_BACK, T_RETRY_SAVE, T_DISCARD},
          .button_count = 3, .destructive_buttons = 4u};
      if (!ui_modal_open_request(&g, &ui, &test_modal)) {
        fprintf(stderr, "SDL modal request regression\n");
        app_shutdown(&g); return 1;
      }
      app_frame(&g, &game, &ui);
      SDL_Event modal_event; SDL_zero(modal_event);
      modal_event.type = SDL_KEYDOWN;
      modal_event.key.type = SDL_KEYDOWN;
      modal_event.key.keysym.sym = SDLK_RETURN;
      modal_event.key.keysym.scancode = SDL_SCANCODE_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons != 0) {
        fprintf(stderr, "SDL modal default-cancel regression\n");
        app_shutdown(&g); return 1;
      }
      test_modal.binding = ui_modal_current_binding(&settings_persistence,&ui);
      if (!ui_modal_open_request(&g, &ui, &test_modal)) {
        fprintf(stderr, "SDL modal reopen regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym = SDLK_TAB;
      if (ui_prepare_event(&modal_event) || ui_modal.focus != 1) {
        fprintf(stderr, "SDL modal keyboard focus regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym = SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active) {
        fprintf(stderr, "SDL modal keyboard completion regression\n");
        app_shutdown(&g); return 1;
      }
      AppModalResult smoke_result;
      if (!ui_modal_take_result(&smoke_result) ||
          smoke_result.action != APP_MODAL_EXIT ||
          smoke_result.button != 1 || ui.pause_reasons != 0) {
        fprintf(stderr, "SDL modal once-only Retry regression\n");
        app_shutdown(&g); return 1;
      }
      test_modal.binding=ui_modal_current_binding(&settings_persistence,&ui);
      if (!ui_modal_open_request(&g, &ui, &test_modal)) {
        fprintf(stderr, "SDL modal pointer setup regression\n");
        app_shutdown(&g); return 1;
      }
      UiModalLayout modal_layout = ui_modal_layout(&g,3);
      /* Scroll controls must not choose an action, steal decision focus,
         release the modal pause or mutate the underlying game. */
      unsigned scroll_focus=ui_modal.focus;
      unsigned scroll_pause=ui.pause_reasons;
      Game scroll_game_before=game;
      ui_modal_scroll_max_px=300;
      SDL_Event scroll_event; SDL_zero(scroll_event);
      scroll_event.type=SDL_FINGERDOWN;
      scroll_event.tfinger.type=SDL_FINGERDOWN;
      scroll_event.tfinger.touchId=71;scroll_event.tfinger.fingerId=72;
      scroll_event.tfinger.x=(float)(modal_layout.scroll_down.x+24)/g.width;
      scroll_event.tfinger.y=(float)(modal_layout.scroll_down.y+24)/g.height;
      if (ui_prepare_event(&scroll_event) || ui_modal_scroll_px!=0) {
        fprintf(stderr,"modal scroll press activation regression\n");
        app_shutdown(&g);return 1;
      }
      scroll_event.type=SDL_FINGERUP;scroll_event.tfinger.type=SDL_FINGERUP;
      if (ui_prepare_event(&scroll_event) || ui_modal_scroll_px<=0 ||
          !ui_modal.active || ui_modal_has_pending() ||
          ui_modal.focus!=scroll_focus || ui.pause_reasons!=scroll_pause ||
          memcmp(&game,&scroll_game_before,sizeof(game))!=0) {
        fprintf(stderr,"modal touch scrolling changed decision/game regression\n");
        app_shutdown(&g);return 1;
      }
      int scrolled=ui_modal_scroll_px;
      SDL_Event duplicate; SDL_zero(duplicate);
      duplicate.type=SDL_MOUSEBUTTONDOWN;
      duplicate.button.type=SDL_MOUSEBUTTONDOWN;
      duplicate.button.which=SDL_TOUCH_MOUSEID;
      duplicate.button.button=SDL_BUTTON_LEFT;
      duplicate.button.x=modal_layout.scroll_down.x+24;
      duplicate.button.y=modal_layout.scroll_down.y+24;
      (void)ui_prepare_event(&duplicate);
      duplicate.type=SDL_MOUSEBUTTONUP;duplicate.button.type=SDL_MOUSEBUTTONUP;
      (void)ui_prepare_event(&duplicate);
      if (ui_modal_scroll_px!=scrolled || !ui_modal.active || ui_modal_has_pending()) {
        fprintf(stderr,"modal synthetic mouse scroll duplication regression\n");
        app_shutdown(&g);return 1;
      }
      scroll_event.type=SDL_FINGERDOWN;scroll_event.tfinger.type=SDL_FINGERDOWN;
      (void)ui_prepare_event(&scroll_event);
      scroll_event.type=SDL_FINGERMOTION;scroll_event.tfinger.type=SDL_FINGERMOTION;
      scroll_event.tfinger.x=0.0f;scroll_event.tfinger.y=0.0f;
      (void)ui_prepare_event(&scroll_event);
      scroll_event.type=SDL_FINGERUP;scroll_event.tfinger.type=SDL_FINGERUP;
      (void)ui_prepare_event(&scroll_event);
      if (ui_modal_scroll_px!=scrolled || ui_modal_has_pending()) {
        fprintf(stderr,"modal scroll canceled release regression\n");
        app_shutdown(&g);return 1;
      }
      help_scroll_max_px=200;help_scroll_set(70);
      help_scroll_by(INT64_MAX);
      if (help_scroll_px!=200) {app_shutdown(&g);return 1;}
      help_scroll_by(INT64_MIN);
      if (help_scroll_px!=0) {app_shutdown(&g);return 1;}
      help_scroll_reset();
      ui_modal_scroll_by(INT64_MAX);
      if (ui_modal_scroll_px!=ui_modal_scroll_max_px) {
        app_shutdown(&g);return 1;
      }
      ui_modal_scroll_by(INT64_MIN);
      if (ui_modal_scroll_px!=0) {app_shutdown(&g);return 1;}
      ui_modal_scroll_max_px=0;
      int tx=modal_layout.buttons[2].x+modal_layout.buttons[2].w/2;
      int ty=modal_layout.buttons[2].y+modal_layout.buttons[2].h/2;
      SDL_zero(modal_event);
      modal_event.type = SDL_MOUSEBUTTONDOWN;
      modal_event.button.type = SDL_MOUSEBUTTONDOWN;
      modal_event.button.button = SDL_BUTTON_LEFT;
      modal_event.button.x=tx;modal_event.button.y=ty;
      if (ui_prepare_event(&modal_event) || !ui_modal.active ||
          ui_modal_has_pending()) {
        fprintf(stderr, "SDL modal pointer-down regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.type = SDL_MOUSEBUTTONUP;
      modal_event.button.type = SDL_MOUSEBUTTONUP;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          smoke_result.button != 2 || smoke_result.action != APP_MODAL_EXIT ||
          ui.pause_reasons != 0) {
        fprintf(stderr, "SDL modal pointer-release regression\n");
        app_shutdown(&g); return 1;
      }
      test_modal.binding=ui_modal_current_binding(&settings_persistence,&ui);
      if (!ui_modal_open_request(&g, &ui, &test_modal)) {
        fprintf(stderr, "SDL modal touch setup regression\n");
        app_shutdown(&g); return 1;
      }
      SDL_zero(modal_event);
      modal_event.type=SDL_FINGERDOWN;
      modal_event.tfinger.type=SDL_FINGERDOWN;
      modal_event.tfinger.touchId=42;
      modal_event.tfinger.fingerId=43;
      modal_event.tfinger.x=(float)tx/g.width;
      modal_event.tfinger.y=(float)ty/g.height;
      if (ui_prepare_event(&modal_event) || !ui_modal.active ||
          ui_modal_has_pending()) {
        fprintf(stderr, "SDL modal touch-down regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.type=SDL_FINGERUP;
      modal_event.tfinger.type=SDL_FINGERUP;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          smoke_result.button != 2 || smoke_result.action != APP_MODAL_EXIT) {
        fprintf(stderr, "SDL modal touch-release regression\n");
        app_shutdown(&g); return 1;
      }
      test_modal.binding=ui_modal_current_binding(&settings_persistence,&ui);
      if (!ui_modal_open_request(&g, &ui, &test_modal)) {
        fprintf(stderr, "SDL modal lifecycle setup regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_pause(&ui, PAUSE_FOCUS);
      ui_modal_invalidate();
      if (ui_modal.active || ui_modal_has_pending() ||
          ui.pause_reasons != PAUSE_FOCUS) {
        fprintf(stderr, "SDL modal focus-pause ownership regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_resume(&ui, PAUSE_FOCUS);
      if (!ui_modal_message(&g, &ui, T_ABOUT, T_LINK_ERROR)) {
        fprintf(stderr, "SDL modal message setup regression\n");
        app_shutdown(&g); return 1;
      }
      app_frame(&g, &game, &ui);
      SDL_zero(modal_event);
      modal_event.type=SDL_KEYDOWN;
      modal_event.key.type=SDL_KEYDOWN;
      modal_event.key.keysym.sym=SDLK_ESCAPE;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=0) {
        fprintf(stderr, "SDL modal message Back regression\n");
        app_shutdown(&g); return 1;
      }
      if (!ui_modal_open_home(&settings_persistence,&ui,&g)) {
        fprintf(stderr, "SDL modal Home setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          smoke_result.action!=APP_MODAL_HOME ||
          smoke_result.button!=1 || ui.pause_reasons!=0) {
        fprintf(stderr, "SDL modal Home Retry regression\n");
        app_shutdown(&g); return 1;
      }
      /* Simulated library rows exercise native-owner SDL dispatch. No
         record is recovered or modified in this smoke fixture. */
      GamesBrowser saved_library_browser = games_browser;
      GamesRow modal_rows[2] = {0};
      modal_rows[0].entry.id = (GameAttemptId){1, 101};
      modal_rows[0].entry.revision = 7;
      modal_rows[0].entry.status = STORE_CORRUPT;
      modal_rows[0].entry.previous_status = STORE_OK;
      modal_rows[1].entry.id = (GameAttemptId){1, 202};
      modal_rows[1].entry.revision = 8;
      modal_rows[1].entry.status = STORE_CORRUPT;
      modal_rows[1].entry.previous_status = STORE_OK;
      games_browser = (GamesBrowser){.rows=modal_rows, .count=2,
                                    .capacity=2, .selected=0};
      ui.screen = APP_SCREEN_GAMES;
      ui.pause_reasons = PAUSE_MODAL;
      if (!games_browser_recover_selected(&settings_persistence, &game, &ui,
                                          &g)) {
        fprintf(stderr, "library recovery modal setup regression\n");
        app_shutdown(&g); return 1;
      }
      SDL_zero(modal_event);
      modal_event.type=SDL_KEYDOWN;
      modal_event.key.type=SDL_KEYDOWN;
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      games_browser.selected=1;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr, "library stale-selection confirmation regression\n");
        app_shutdown(&g); return 1;
      }
      games_browser.selected=0;
      if (!games_browser_recover_selected(&settings_persistence, &game, &ui,
                                          &g)) {
        fprintf(stderr, "library recovery modal reopen regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr, "library recovery safe-Back regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_recover_selected(&settings_persistence, &game, &ui,
                                          &g)) {
        fprintf(stderr, "library recovery confirmation setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          smoke_result.action!=APP_MODAL_RECOVER_RECORD ||
          smoke_result.button!=1 || ui.pause_reasons!=PAUSE_MODAL ||
          !app_modal_binding_equal(smoke_result.binding,
              ui_modal_dispatch_binding(&settings_persistence,&ui,
                                        smoke_result.action))) {
        fprintf(stderr, "library recovery one-shot event regression\n");
        app_shutdown(&g); return 1;
      }
      /* Replay acceptance is bound to a finished record, not its row. */
      modal_rows[0].entry.status=STORE_OK;
      modal_rows[0].entry.kind=GAME_RECORD_EXACT;
      modal_rows[0].entry.result.status=SESSION_WON;
      modal_rows[1].entry.status=STORE_OK;
      modal_rows[1].entry.kind=GAME_RECORD_EXACT;
      modal_rows[1].entry.result.status=SESSION_WON;
      if (!games_browser_replay_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Replay setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Replay safe-default regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_replay_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Replay stale-selection setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      games_browser.selected=1;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Replay stale-selection regression\n");
        app_shutdown(&g); return 1;
      }
      games_browser.selected=0;
      if (!games_browser_replay_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Replay stale-revision setup regression\n");
        app_shutdown(&g); return 1;
      }
      ++modal_rows[0].entry.revision;
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Replay stale-revision regression\n");
        app_shutdown(&g); return 1;
      }
      --modal_rows[0].entry.revision;
      if (!games_browser_replay_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Replay confirmation setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          ui_modal_has_pending() ||
          smoke_result.action!=APP_MODAL_REPLAY ||
          smoke_result.button!=1 || ui.pause_reasons!=PAUSE_MODAL ||
          !app_modal_binding_equal(smoke_result.binding,
              ui_modal_dispatch_binding(&settings_persistence,&ui,
                                        smoke_result.action))) {
        fprintf(stderr,"library Replay one-shot event regression\n");
        app_shutdown(&g); return 1;
      }
      /* A choice accepted by SDL is still transient until the main owner
         dispatches it. A subsequent focus/resize event must discard it. */
      if (!games_browser_replay_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"Replay queued cancellation setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || !ui_modal_has_pending()) {
        fprintf(stderr,"Replay queued acceptance setup regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_pause(&ui, PAUSE_FOCUS);
      ui_modal_invalidate(); /* Focus loss before main-owner continuation. */
      if (ui_modal_has_pending() || ui_modal.active ||
          ui.pause_reasons != (PAUSE_MODAL | PAUSE_FOCUS)) {
        fprintf(stderr,"Replay queued choice survived focus loss\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_resume(&ui, PAUSE_FOCUS);
      if (!games_browser_delete_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Delete modal setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Delete default-cancel regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_delete_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Delete stale setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      games_browser.selected=1;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Delete stale-selection regression\n");
        app_shutdown(&g); return 1;
      }
      games_browser.selected=0;
      if (!games_browser_delete_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Delete stale-revision setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      ++modal_rows[0].entry.revision;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"library Delete stale-revision regression\n");
        app_shutdown(&g); return 1;
      }
      --modal_rows[0].entry.revision;
      if (!games_browser_delete_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"library Delete confirmation setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          ui_modal_has_pending() ||
          smoke_result.action!=APP_MODAL_DELETE ||
          smoke_result.button!=1 || ui.pause_reasons!=PAUSE_MODAL ||
          !app_modal_binding_equal(smoke_result.binding,
              ui_modal_dispatch_binding(&settings_persistence,&ui,
                                        smoke_result.action))) {
        fprintf(stderr,"library Delete one-shot event regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_delete_selected(&settings_persistence,&game,&ui,&g)) {
        fprintf(stderr,"mixed-pointer modal setup regression\n");
        app_shutdown(&g); return 1;
      }
      UiModalLayout ml=ui_modal_layout(&g,2);
      int mx=ml.buttons[1].x+ml.buttons[1].w/2;
      int my=ml.buttons[1].y+ml.buttons[1].h/2;
      SDL_zero(modal_event);
      modal_event.type=SDL_FINGERDOWN;
      modal_event.tfinger.type=SDL_FINGERDOWN;
      modal_event.tfinger.touchId=9;
      modal_event.tfinger.fingerId=10;
      modal_event.tfinger.x=(float)mx/g.width;
      modal_event.tfinger.y=(float)my/g.height;
      (void)ui_prepare_event(&modal_event);
      SDL_zero(modal_event);
      modal_event.type=SDL_MOUSEBUTTONUP;
      modal_event.button.type=SDL_MOUSEBUTTONUP;
      modal_event.button.button=SDL_BUTTON_LEFT;
      modal_event.button.x=mx;
      modal_event.button.y=my;
      (void)ui_prepare_event(&modal_event);
      if (!ui_modal.active || ui_modal_has_pending()) {
        fprintf(stderr,"mixed-pointer false-confirm regression\n");
        app_shutdown(&g); return 1;
      }
      ui_modal_cancel_current();
      AppModalBinding conflict_binding;
      if (!games_browser_modal_binding(&settings_persistence,&ui,
                                       &conflict_binding)) {
        fprintf(stderr,"Replay pending identity regression\n");
        app_shutdown(&g); return 1;
      }
      GameReplayIntent mock_pending={
          .source_id=modal_rows[0].entry.id,
          .attempt_id=(GameAttemptId){55,66},
          .state=GAME_REPLAY_PREPARED};
      if (!games_browser_pending_dialog(&settings_persistence,&ui,&g,
                                         conflict_binding,mock_pending,
                                         T_GAMES_REPLAY_PENDING_OTHER)) {
        fprintf(stderr,"Replay pending modal setup regression\n");
        app_shutdown(&g); return 1;
      }
      SDL_zero(modal_event);
      modal_event.type=SDL_KEYDOWN;
      modal_event.key.type=SDL_KEYDOWN;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"Replay pending safe-cancel regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_pending_dialog(&settings_persistence,&ui,&g,
                                         conflict_binding,mock_pending,
                                         T_GAMES_REPLAY_PENDING_CONFLICT)) {
        fprintf(stderr,"Replay pending conflict setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      games_browser.selected=1;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"Replay pending stale-selection regression\n");
        app_shutdown(&g); return 1;
      }
      games_browser.selected=0;
      if (!games_browser_pending_dialog(&settings_persistence,&ui,&g,
                                         conflict_binding,mock_pending,
                                         T_GAMES_REPLAY_PENDING_CONFLICT)) {
        fprintf(stderr,"Replay pending choice setup regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      (void)ui_prepare_event(&modal_event);
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) ||
          !ui_modal_take_result(&smoke_result) ||
          ui_modal_has_pending() ||
          smoke_result.action!=APP_MODAL_REPLAY_CONFLICT ||
          smoke_result.button!=1 || ui.pause_reasons!=PAUSE_MODAL ||
          !games_replay_conflict.armed) {
        fprintf(stderr,"Replay pending one-shot regression\n");
        app_shutdown(&g); return 1;
      }
      AppModalBinding invalid_pending_binding=smoke_result.binding;
      ++invalid_pending_binding.revision;
      if (games_browser_pending_accepted(&settings_persistence,&game,&ui,
                                         &g,invalid_pending_binding) ||
          games_replay_conflict.armed) {
        fprintf(stderr,"Replay pending stale continuation regression\n");
        app_shutdown(&g); return 1;
      }
      /* Terminal records cannot enter Replay's departing-save gate. */
      ProfileSlot replay_keep_slot={0};
      replay_keep_slot.present=true;
      replay_keep_slot.value.started=true;
      replay_keep_slot.value.session.status=SESSION_WON;
      if (games_browser_replay_keep_required(&replay_keep_slot)) {
        fprintf(stderr,"Replay terminal-win keep regression\n");
        app_shutdown(&g); return 1;
      }
      replay_keep_slot.value.session.status=SESSION_INTERRUPTED;
      if (games_browser_replay_keep_required(&replay_keep_slot)) {
        fprintf(stderr,"Replay terminal-interrupted keep regression\n");
        app_shutdown(&g); return 1;
      }
      replay_keep_slot.value.session.status=SESSION_ACTIVE;
      if (!games_browser_replay_keep_required(&replay_keep_slot)) {
        fprintf(stderr,"Replay active unsaved keep regression\n");
        app_shutdown(&g); return 1;
      }
      replay_keep_slot.value.explicitly_saved=true;
      if (games_browser_replay_keep_required(&replay_keep_slot)) {
        fprintf(stderr,"Replay active saved keep regression\n");
        app_shutdown(&g); return 1;
      }
      AppModalBinding save_gate_binding;
      if (!games_browser_modal_binding(&settings_persistence,&ui,
                                       &save_gate_binding) ||
          !games_browser_replay_offer(&settings_persistence,&ui,&g,
              save_gate_binding,APP_MODAL_REPLAY_CHECKPOINT,false)) {
        fprintf(stderr,"Replay checkpoint gate setup regression\n");
        app_shutdown(&g); return 1;
      }
      SDL_zero(modal_event);
      modal_event.type=SDL_KEYDOWN;
      modal_event.key.type=SDL_KEYDOWN;
      modal_event.key.keysym.sym=SDLK_RETURN;
      if (ui_prepare_event(&modal_event) || ui_modal.active ||
          ui_modal_has_pending() || ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"Replay checkpoint default-cancel regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_replay_offer(&settings_persistence,&ui,&g,
              save_gate_binding,APP_MODAL_REPLAY_KEEP,true)) {
        fprintf(stderr,"Replay retention gate setup regression\n");
        app_shutdown(&g); return 1;
      }
      /* Use explicit event-local modifiers. Shift+Tab must wrap back,
         ordinary Tab forward, and arrows must select Discard deliberately. */
      if (ui_modal.focus!=0) {
        fprintf(stderr,"Replay retention initial focus regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_TAB;
      modal_event.key.keysym.mod=KMOD_SHIFT;
      (void)ui_prepare_event(&modal_event);
      if (ui_modal.focus!=2) {
        fprintf(stderr,"Replay retention reverse-tab regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.mod=KMOD_NONE;
      (void)ui_prepare_event(&modal_event);
      if (ui_modal.focus!=0) {
        fprintf(stderr,"Replay retention forward-tab regression\n");
        app_shutdown(&g); return 1;
      }
      modal_event.key.keysym.sym=SDLK_RIGHT;
      (void)ui_prepare_event(&modal_event);
      unsigned first_replay_focus=ui_modal.focus;
      (void)ui_prepare_event(&modal_event);
      unsigned second_replay_focus=ui_modal.focus;
      modal_event.key.keysym.sym=SDLK_RETURN;
      bool replay_enter_leaked=ui_prepare_event(&modal_event);
      bool replay_choice_ready=ui_modal_take_result(&smoke_result);
      if (first_replay_focus!=1 || second_replay_focus!=2 ||
          replay_enter_leaked || !replay_choice_ready ||
          smoke_result.action!=APP_MODAL_REPLAY_KEEP ||
          smoke_result.button!=2 || ui.pause_reasons!=PAUSE_MODAL ||
          !app_modal_binding_equal(smoke_result.binding,save_gate_binding)) {
        fprintf(stderr,"Replay retention explicit-choice regression: "
                "first_focus=%u second_focus=%u entered=%d ready=%d "
                "resolution=%u action=%u button=%u pause=%u\n",
                first_replay_focus,second_replay_focus,
                replay_enter_leaked,replay_choice_ready,
                (unsigned)smoke_result.resolution,
                (unsigned)smoke_result.action,smoke_result.button,
                ui.pause_reasons);
        app_shutdown(&g); return 1;
      }
      AppModalBinding stale_gate_binding=smoke_result.binding;
      ++stale_gate_binding.revision;
      if (games_browser_replay_gate_chosen(
              &settings_persistence,&game,&ui,&g,stale_gate_binding,
              APP_MODAL_REPLAY_KEEP,smoke_result.button) ||
          games_replay_gate.action!=APP_MODAL_ACTION_NONE) {
        fprintf(stderr,"Replay retention stale-continuation regression\n");
        app_shutdown(&g); return 1;
      }
      if (!games_browser_replay_offer(&settings_persistence,&ui,&g,
              save_gate_binding,APP_MODAL_REPLAY_RETAIN_RETRY,false)) {
        fprintf(stderr,"Replay retention Retry setup regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_pause(&ui,PAUSE_FOCUS);
      ui_modal_invalidate();
      if (ui_modal.active || ui_modal_has_pending() ||
          ui.pause_reasons!=(PAUSE_MODAL|PAUSE_FOCUS)) {
        fprintf(stderr,"Replay save lifecycle-cancel regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_resume(&ui,PAUSE_FOCUS);
      /* An unresolved post-rename activation must never be overwritten
         by ordinary periodic/manual retry paths on the native owner. */
      bool prior_activation_guard=settings_persistence.replay_activation_unresolved;
      settings_persistence.replay_activation_unresolved=true;
      if (persistence_flush(&settings_persistence) ||
          persistence_retry_current(&settings_persistence,&game,&ui) ||
          games_browser_daily_flush_verified(&settings_persistence) ||
          games_browser_commit_profile(&settings_persistence,&game,&ui,
              &g,false,&settings_persistence.profile,false)) {
        fprintf(stderr,"Replay uncertain-profile checkpoint regression\n");
        app_shutdown(&g); return 1;
      }
      if (games_browser_activate(&settings_persistence,&game,&ui,&g) ||
          !ui_modal.active) {
        fprintf(stderr,"Replay uncertain-profile Discard gate regression\n");
        app_shutdown(&g); return 1;
      }
      ui_modal_cancel_current();
      if (ui.pause_reasons!=PAUSE_MODAL) {
        fprintf(stderr,"Replay uncertain-profile pause regression\n");
        app_shutdown(&g); return 1;
      }
      settings_persistence.replay_activation_unresolved=prior_activation_guard;

      /* Inject an absent renderer handle without destroying the real SDL
         renderer; assert blocked input/frame and explicit one-shot restore. */
      SDL_Renderer *saved_renderer=g.ren;
      g.ren=NULL;
      bool failed_restore=app_restore_renderer_resources(&g,&ui);
      g.ren=saved_renderer;
      if (failed_restore || g.renderer_ready || g.dirty ||
          (ui.pause_reasons & PAUSE_FOCUS)==0) {
        fprintf(stderr,"renderer unavailable transition regression\n");
        app_shutdown(&g); return 1;
      }
      SDL_zero(modal_event);
      modal_event.type=SDL_MOUSEBUTTONDOWN;
      modal_event.button.type=SDL_MOUSEBUTTONDOWN;
      modal_event.button.button=SDL_BUTTON_LEFT;
      if (ui_prepare_event(&modal_event) || ui_modal_has_pending()) {
        fprintf(stderr,"renderer unavailable input leakage regression\n");
        app_shutdown(&g); return 1;
      }
      g.dirty=true;
      app_frame(&g,&game,&ui);
      if (g.dirty || g.renderer_ready) {
        fprintf(stderr,"renderer unavailable draw regression\n");
        app_shutdown(&g); return 1;
      }
      Game recovery_game_before=game;
      bool recovery_running=true;
      int recovery_exit_status=0;
      renderer_recovery_sync(&g,&ui,true);
      int first_token=SDL_AtomicGet(&renderer_recovery_token);
      renderer_recovery_submit(first_token+1,true);
      if (!first_token || SDL_AtomicGet(&renderer_recovery_command)) {
        fprintf(stderr,"renderer fallback stale-action regression\n");
        app_shutdown(&g);return 1;
      }
      renderer_recovery_submit(first_token,false);
      renderer_recovery_submit(first_token,true); /* First choice wins. */
      g.ren=NULL;
      renderer_recovery_dispatch(NULL,&game,&ui,&g,&recovery_running,
                                 &recovery_exit_status);
      g.ren=saved_renderer;
      int retry_token=SDL_AtomicGet(&renderer_recovery_token);
      if (!recovery_running || g.renderer_ready || retry_token==first_token ||
          !retry_token || SDL_AtomicGet(&renderer_recovery_command)) {
        fprintf(stderr,"renderer fallback failed-retry regression\n");
        app_shutdown(&g);return 1;
      }
      renderer_recovery_submit(retry_token,false);
      app_suspended=true;
      renderer_recovery_sync(&g,&ui,false);
      renderer_recovery_dispatch(NULL,&game,&ui,&g,&recovery_running,
                                 &recovery_exit_status);
      if (g.renderer_ready || SDL_AtomicGet(&renderer_recovery_token)) {
        fprintf(stderr,"renderer fallback background-choice regression\n");
        app_shutdown(&g);return 1;
      }
      app_suspended=false;
      renderer_recovery_sync(&g,&ui,false);
      renderer_recovery_submit(retry_token,true); /* Old surface consent. */
      int foreground_token=SDL_AtomicGet(&renderer_recovery_token);
      renderer_recovery_submit(foreground_token,false);
      renderer_recovery_dispatch(NULL,&game,&ui,&g,&recovery_running,
                                 &recovery_exit_status);
      if (!recovery_running || recovery_exit_status || !g.renderer_ready ||
          SDL_AtomicGet(&renderer_recovery_token) ||
          (ui.pause_reasons & PAUSE_FOCUS)==0 ||
          memcmp(&game,&recovery_game_before,sizeof(game))!=0) {
        fprintf(stderr,"renderer fallback foreground-retry regression\n");
        app_shutdown(&g);return 1;
      }
      renderer_recovery_submit(foreground_token,true);
      if (SDL_AtomicGet(&renderer_recovery_command)) {
        fprintf(stderr,"renderer fallback recovered-action regression\n");
        app_shutdown(&g);return 1;
      }
      app_mark_renderer_unavailable(&g,&ui);
      SDL_zero(modal_event);
      modal_event.type=SDL_KEYDOWN;
      modal_event.key.type=SDL_KEYDOWN;
      modal_event.key.keysym.sym=SDLK_r;
      if (ui_prepare_event(&modal_event) || !g.renderer_ready ||
          !g.dirty || (ui.pause_reasons & PAUSE_FOCUS)==0) {
        fprintf(stderr,"renderer explicit restore regression\n");
        app_shutdown(&g); return 1;
      }
      /* Route an actual failed resize metrics call through the same
         fail-closed state; restoration must not release focus pause. */
      g.ren=NULL;
      bool bad_resize=app_resize_renderer_metrics(&g,&ui,g.width,g.height);
      g.ren=saved_renderer;
      if (bad_resize || g.renderer_ready || g.dirty ||
          (ui.pause_reasons & PAUSE_FOCUS)==0) {
        fprintf(stderr,"renderer failed-resize gate regression\n");
        app_shutdown(&g); return 1;
      }
      if (!app_refresh_renderer_metrics(&g,&ui) ||
          !g.renderer_ready || !g.dirty ||
          (ui.pause_reasons & PAUSE_FOCUS)==0) {
        fprintf(stderr,"renderer resize restoration regression\n");
        app_shutdown(&g); return 1;
      }
      /* A missing font alias simulates the cache emptied by a failed
         font reopen: same-scale metrics retry must repopulate the cache. */
      g.font_big=NULL;
      if (!app_refresh_renderer_metrics(&g,&ui) || !g.font_big ||
          !g.renderer_ready) {
        fprintf(stderr,"renderer same-scale font recovery regression\n");
        app_shutdown(&g); return 1;
      }
      (void)clock_resume(&ui,PAUSE_FOCUS);
      games_browser=saved_library_browser;
      ui.pause_reasons=0;
      ui.screen=SCR_PLAY;
      audio_persistence = NULL;
    }
    if (screenshot_dir) {
      enum {
        REVIEW_HOME_EMPTY=0, REVIEW_HOME_SAVE, REVIEW_NOTES, REVIEW_CONFLICT,
        REVIEW_HINT, REVIEW_SAVE_ERROR, REVIEW_RESULT_SAVE_ERROR, REVIEW_PAUSE, REVIEW_LOSS, REVIEW_WIN,
        REVIEW_HELP, REVIEW_SETTINGS, REVIEW_ABOUT,
        REVIEW_GAMES_EMPTY, REVIEW_GAMES_ACTIVE, REVIEW_GAMES_UNAVAILABLE,
        REVIEW_GAMES_RECOVER, REVIEW_GAMES_FINISHED, REVIEW_GAMES_DETAIL,
        REVIEW_HOME_DAILY_LOADING, REVIEW_HOME_DAILY_OLDER,
        REVIEW_HOME_DAILY_FINISHED, REVIEW_JOURNEY_EMPTY, REVIEW_RETRY_EMPTY,
        REVIEW_LEAVE_DIALOG, REVIEW_STATE_COUNT
      };
      const int sizes[][2]={{640,480},{1024,768},{1366,768},{360,640},{1920,1080},{412,892}};
      const char*state_names[REVIEW_STATE_COUNT]={
        "home-empty","home-save","notes","conflict","hint","save-error",
        "result-save-error","pause","loss","win","help","settings","about",
        "games-empty","games-active","games-unavailable",
        "games-recover","games-finished","games-detail",
        "home-daily-loading","home-daily-older","home-daily-finished",
        "journey-empty","retry-empty","leave-dialog"
      };
      if(!make_directory(screenshot_dir)){
        fprintf(stderr,"cannot create screenshot directory: %s\n",screenshot_dir);
        app_shutdown(&g);return 1;
      }
      char manifest_path[PATH_MAX];
      if(!path_join(manifest_path,sizeof(manifest_path),screenshot_dir,"MANIFEST.tsv",'/')){
        app_shutdown(&g);return 1;
      }
      FILE*manifest=fopen(manifest_path,"wb");
      if(!manifest){fprintf(stderr,"cannot create UI review manifest\n");app_shutdown(&g);return 1;}
      fprintf(manifest,"file\twidth\theight\tstate\tlanguage\ttheme\tfocus\tfx\tfy\tfw\tfh\tscroll\tscroll_max\taudio_visible\taudio_popup\taudio_pressed\n");

      Game review_base=game;
      Persistence review_persistence;memset(&review_persistence,0,sizeof(review_persistence));
      save_policy_init(&review_persistence.save_policy);
      review_persistence.enabled=true;
      audio_persistence=&review_persistence;audio_gfx=&g;audio_ui=&ui;

      for(unsigned n=0;n<sizeof(sizes)/sizeof(sizes[0]);++n){
        for(int state=0;state<REVIEW_STATE_COUNT;++state){
          SDL_SetWindowMinimumSize(g.win,1,1);SDL_SetWindowSize(g.win,sizes[n][0],sizes[n][1]);
          SDL_PumpEvents();
          if(!gfx_refresh_metrics(&g)){fclose(manifest);app_shutdown(&g);return 1;}
          if(g.width!=sizes[n][0]||g.height!=sizes[n][1]){
            fprintf(stderr,"renderer refused %dx%d (got %dx%d)\n",sizes[n][0],sizes[n][1],g.width,g.height);
            fclose(manifest);app_shutdown(&g);return 1;
          }

          g.mobile_layout=n==5;
          ui_modal_cancel_current();
          ui_modal_pending=(AppModalResult){0};
          game=review_base;app_state_init(&ui);set_mode_params(&ui);
          ui.session_open=true;ui.has_session=false;
          ui.language=(Language)((n+state)%LANG_COUNT);
          ui.dark_theme=((n*REVIEW_STATE_COUNT+state)&1)==0;
          ui.reduced_motion=true;
          settings_open=false;settings_slider_drag=SETTINGS_DRAG_NONE;
          ui_audio_control_cancel_interaction();
          help_scroll_reset();
          info_keyboard_focus=INFO_FOCUS_BACK;result_keyboard_focus=0;
          pause_keyboard_focus=0;hint_keyboard_focus=HINT_FOCUS_PRIMARY;
          play_keyboard_focus=-1;
          free(games_browser.rows);
          memset(&games_browser, 0, sizeof(games_browser));
          save_policy_init(&review_persistence.save_policy);
          daily_lookup_scanning=false;

          const char*focus="none";SDL_Rect focus_rect={0,0,0,0};
          AppGeometry geometry;
          if(!get_geometry(&g,&ui,&geometry)){fclose(manifest);app_shutdown(&g);return 1;}

          switch(state){
            case REVIEW_HOME_EMPTY:
              ui.screen=SCR_TITLE;home_focus=HOME_FOCUS_NEW;focus="new-game";
              focus_rect=sdl_rect(geometry.home_primary[0]);break;
            case REVIEW_HOME_SAVE:
              ui.screen=SCR_TITLE;ui.has_session=true;ui.normal_resume.present=true;
              ui.normal_resume.can_continue=true;ui.normal_resume.mode=MODE_CLASSIC;
              ui.normal_resume.difficulty=DIFFICULTY_MEDIUM;ui.normal_resume.elapsed_ms=754000;
              home_focus=HOME_FOCUS_CONTINUE;focus="continue";
              focus_rect=sdl_rect(geometry.home_primary[1]);break;
            case REVIEW_HOME_DAILY_LOADING:
            case REVIEW_HOME_DAILY_OLDER:
            case REVIEW_HOME_DAILY_FINISHED:
              ui.screen=SCR_TITLE;
              home_focus=HOME_FOCUS_DAILY;
              focus="daily";
              focus_rect=sdl_rect(geometry.home_primary[2]);
              if(state==REVIEW_HOME_DAILY_LOADING) {
                daily_lookup_scanning=true;
              }else{
                ui.daily_resume.present=true;
                ui.daily_resume.year=2026;
                ui.daily_resume.month=10;
                ui.daily_resume.day=state==REVIEW_HOME_DAILY_OLDER?12:13;
                ui.daily_resume.difficulty=DIFFICULTY_MEDIUM;
                ui.daily_resume.elapsed_ms=72000;
                ui.daily_resume.can_continue=state==REVIEW_HOME_DAILY_OLDER;
                ui.daily_resume.completed=state==REVIEW_HOME_DAILY_FINISHED;
                ui.daily_resume.won=state==REVIEW_HOME_DAILY_FINISHED;
                if (ui.daily_resume.won && !local_date(&ui.daily_resume.year,
                    &ui.daily_resume.month,&ui.daily_resume.day)) return 1;
              }
              break;
            case REVIEW_LEAVE_DIALOG:{
              ui.screen=SCR_TITLE;
              AppModalRequest request={.kind=APP_MODAL_CONFIRM,
                  .action=APP_MODAL_NEW_KEEP,.binding=ui_modal_new_game_binding(&review_persistence,&ui),
                  .title=T_GAMES_KEEP_TITLE,.body=T_GAMES_NEW_PROMPT,
                  .buttons={T_CANCEL,T_LEAVE_SAVE,T_LEAVE_ABANDON},
                  .button_count=3,.destructive_buttons=4};
              if(!ui_modal_open_request(&g,&ui,&request)) { fclose(manifest);app_shutdown(&g);return 1; }
              (void)app_modal_focus(&ui_modal,ui_modal.serial,2);
              focus="abandon";focus_rect=ui_modal_layout(&g,3).buttons[2];break;
            }
            case REVIEW_JOURNEY_EMPTY:
            case REVIEW_RETRY_EMPTY:
            case REVIEW_GAMES_EMPTY:{
              ui.screen=APP_SCREEN_GAMES;
              games_browser.view=state==REVIEW_JOURNEY_EMPTY?JOURNEY_WON:
                  state==REVIEW_RETRY_EMPTY?JOURNEY_RETRY:GAMES_SAVED;
              games_browser.focus=2;
              GamesBrowserLayout lay=games_browser_layout(&g);
              focus="games-back";focus_rect=lay.back;break;
            }
            case REVIEW_GAMES_ACTIVE:
            case REVIEW_GAMES_UNAVAILABLE:
            case REVIEW_GAMES_RECOVER:
            case REVIEW_GAMES_FINISHED:
            case REVIEW_GAMES_DETAIL:{
              ui.screen=APP_SCREEN_GAMES;
              games_browser.focus=0;
              bool finished=state==REVIEW_GAMES_FINISHED||
                            state==REVIEW_GAMES_DETAIL;
              GameLibraryEntry entry;
              memset(&entry,0,sizeof(entry));
              entry.id=(GameAttemptId){1,2};
              entry.kind=GAME_RECORD_EXACT;
              entry.status=(state==REVIEW_GAMES_UNAVAILABLE ||
                            state==REVIEW_GAMES_RECOVER)?STORE_CORRUPT:STORE_OK;
              entry.previous_status=state==REVIEW_GAMES_RECOVER
                  ? STORE_OK : STORE_NOT_FOUND;
              entry.result.mode=MODE_CLASSIC;
              entry.result.difficulty=DIFFICULTY_MEDIUM;
              entry.result.status=finished?SESSION_WON:SESSION_ACTIVE;
              entry.result.elapsed_ms=754000;
              entry.result.practice=state==REVIEW_GAMES_DETAIL;
              entry.result.assisted=finished;
              games_browser.view=finished?JOURNEY_WON:GAMES_SAVED;
              entry.finished_utc=finished?UINT64_C(1791916200):0;
              if(!games_browser_push(&entry,false)){
                fclose(manifest);app_shutdown(&g);return 1;
              }
              if(finished) { games_browser.rows[0].attempts=3;games_browser.rows[0].setbacks=2; }
              games_browser.preview_valid=state!=REVIEW_GAMES_UNAVAILABLE &&
                  state!=REVIEW_GAMES_RECOVER;
              games_browser.preview.game=game;
              if(state==REVIEW_GAMES_ACTIVE){
                /* Explicitly test the lowest and highest note digits in
                   the saved-board preview; never show hidden answers. */
                games_browser.preview.game.fixed[0]=0;
                games_browser.preview.game.initial[0]=0;
                games_browser.preview.game.puzzle[0]=0;
                games_browser.preview.game.hinted[0]=0;
                games_browser.preview.game.notes[0]=(1u<<1)|(1u<<9);
              }
              if(finished){
                for(int cell=0;cell<81;++cell)
                  if(!games_browser.preview.game.initial[cell])
                    games_browser.preview.game.puzzle[cell]=
                        games_browser.preview.game.solution[cell];
                games_browser.detail_record_valid=true;
                games_browser.detail_record.kind=GAME_RECORD_EXACT;
                games_browser.detail_record.id=entry.id;
                games_browser.detail_record.parent=(GameAttemptId){UINT64_C(0xabc1234500001234),11};
                games_browser.detail_record.original_daily=
                    state==REVIEW_GAMES_DETAIL;
                games_browser.detail_record.original_daily_year=2026;
                games_browser.detail_record.original_daily_month=10;
                games_browser.detail_record.original_daily_day=13;
              }
              games_browser.detail_open=state==REVIEW_GAMES_DETAIL;
              GamesBrowserLayout lay=games_browser_layout(&g);
              if(games_browser.detail_open){
                games_browser.focus=3;
                focus="games-replay";focus_rect=lay.replay;
              }else if(state==REVIEW_GAMES_RECOVER){
                games_browser.focus=1;
                focus="games-recover";
                focus_rect=lay.primary;
              }else{
                focus=state==REVIEW_GAMES_ACTIVE?"games-active":
                      state==REVIEW_GAMES_UNAVAILABLE?"games-unavailable":
                      "games-finished";
                focus_rect=(SDL_Rect){lay.list.x+7,lay.list.y+5,
                                      lay.list.w-14,lay.row_height-7};
              }
              break;
            }
            case REVIEW_NOTES:
              ui.screen=SCR_PLAY;ui.notes_mode=true;ui.sel_r=0;ui.sel_c=0;
              game.fixed[0]=0;game.puzzle[0]=0;game.notes[0]=(1u<<1)|(1u<<3)|(1u<<7);
              play_keyboard_focus=PLAY_FOCUS_NOTES;focus="notes";
              focus_rect=play_focus_rect(&g,&ui,play_keyboard_focus);break;
            case REVIEW_CONFLICT:
              ui.screen=SCR_PLAY;ui.sel_r=0;ui.sel_c=1;
              game.fixed[0]=game.fixed[1]=0;game.puzzle[0]=5;game.puzzle[1]=5;
              play_keyboard_focus=PLAY_FOCUS_VERIFY;focus="verify";
              focus_rect=play_focus_rect(&g,&ui,play_keyboard_focus);break;
            case REVIEW_HINT:
              ui.screen=SCR_PLAY;ui.hint_preview_active=true;
              ui.hint_preview.status=HUMAN_HINT_STALLED;ui.hint_verify_required=false;
              hint_keyboard_focus=HINT_FOCUS_REVEAL;focus="hint-reveal";
              focus_rect=hint_focus_rect(&g,&ui,hint_keyboard_focus);break;
            case REVIEW_SAVE_ERROR:
              ui.screen=SCR_PLAY;
              save_policy_mark(&review_persistence.save_policy,SAVE_DIRTY_NORMAL,now_ms());
              save_policy_record_result(&review_persistence.save_policy,STORE_IO_ERROR,now_ms());
              play_keyboard_focus=PLAY_FOCUS_SAVE_RETRY;focus="retry-save";
              focus_rect=storage_banner_layout(&g,&ui).retry;break;
            case REVIEW_RESULT_SAVE_ERROR:
              ui.screen=SCR_END;ui.result=RES_WIN;ui.pause_reasons=PAUSE_END;
              save_policy_mark(&review_persistence.save_policy,
                               SAVE_DIRTY_RESULTS|SAVE_DIRTY_NORMAL,now_ms());
              save_policy_record_result(&review_persistence.save_policy,
                                        STORE_IO_ERROR,now_ms());
              play_keyboard_focus=PLAY_FOCUS_SAVE_RETRY;focus="retry-save";
              focus_rect=storage_banner_layout(&g,&ui).retry;break;
            case REVIEW_PAUSE:
              ui.screen=SCR_PLAY;ui.pause_reasons=PAUSE_MANUAL;pause_keyboard_focus=1;focus="pause-menu";
              focus_rect=sdl_rect(geometry.pause_buttons[1]);break;
            case REVIEW_LOSS:
              ui.screen=SCR_END;ui.result=RES_LOSE;result_keyboard_focus=0;focus="retry";
              focus_rect=sdl_rect(geometry.end_buttons[0]);break;
            case REVIEW_WIN:
              ui.screen=SCR_END;ui.result=RES_WIN;result_keyboard_focus=1;focus="home";
              focus_rect=sdl_rect(geometry.end_buttons[1]);break;
            case REVIEW_HELP:
              ui.screen=SCR_HELP;info_keyboard_focus=INFO_FOCUS_BACK;focus="back";
              focus_rect=back_rect(&g,&ui);break;
            case REVIEW_SETTINGS:{
              ui.screen=APP_SCREEN_SETTINGS;ui.prev_screen=SCR_PLAY;ui.pause_reasons=PAUSE_MODAL;
              settings_open=true;settings_keyboard_focus=SETTINGS_FOCUS_AUTO_NOTES;focus="auto-notes";
              SettingsPanelLayout p=ui_settings_panel_layout(&g);
              focus_rect=ui_settings_focus_rect(p,settings_keyboard_focus);break;
            }
            case REVIEW_ABOUT:
              ui.screen=SCR_ABOUT;info_keyboard_focus=INFO_FOCUS_LINK_0;focus="about-repository";
              focus_rect=sdl_rect(geometry.about_links[0]);break;
          }

          if(state==REVIEW_HINT||state==REVIEW_PAUSE||state==REVIEW_SETTINGS){
            audio_control_popup_open=true;
            audio_control_pressed=true;
            audio_control_pressed_at_ms=now_ms();
          }
          app_render_ui(&g,&game,&ui);
          int audio_visible=ui_audio_control_available(&ui)?1:0;
          char filename[192],path[PATH_MAX];
          snprintf(filename,sizeof(filename),"%dx%d-%s-%s-%s.bmp",g.width,g.height,
                   state_names[state],language_name(ui.language),ui.dark_theme?"dark":"light");
          if(!path_join(path,sizeof(path),screenshot_dir,filename,'/')||!save_frame(&g,path)){
            fclose(manifest);app_shutdown(&g);return 1;
          }
          fprintf(manifest,"%s\t%d\t%d\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
                  filename,g.width,g.height,state_names[state],language_name(ui.language),
                  ui.dark_theme?"dark":"light",focus,focus_rect.x,focus_rect.y,
                  focus_rect.w,focus_rect.h,help_scroll_px,help_scroll_max_px,
                  audio_visible,audio_control_popup_open?1:0,
                  audio_control_pressed?1:0);
        }
      }

      ui_modal_cancel_current();g.mobile_layout=false;
      daily_lookup_scanning=false;
      free(games_browser.rows);
      memset(&games_browser,0,sizeof(games_browser));
      const int help_audit_sizes[][2]={{360,640},{640,480},{1024,768}};
      for(unsigned n=0;n<sizeof(help_audit_sizes)/sizeof(help_audit_sizes[0]);++n)
        for(int language=0;language<LANG_COUNT;++language)
          for(int dark=0;dark<2;++dark)
            for(int bottom=0;bottom<2;++bottom){
              SDL_SetWindowMinimumSize(g.win,1,1);
              SDL_SetWindowSize(g.win,help_audit_sizes[n][0],help_audit_sizes[n][1]);
              SDL_PumpEvents();
              if(!gfx_refresh_metrics(&g)){fclose(manifest);app_shutdown(&g);return 1;}
              game=review_base;app_state_init(&ui);set_mode_params(&ui);
              ui.language=(Language)language;ui.dark_theme=dark!=0;ui.reduced_motion=true;
              ui.session_open=true;settings_open=false;audio_control_popup_open=false;
              help_scroll_reset();info_keyboard_focus=INFO_FOCUS_BACK;ui.screen=SCR_HELP;
              app_render_ui(&g,&game,&ui);
              if(bottom)help_scroll_set(help_scroll_max_px);
              SDL_Rect focus_rect=back_rect(&g,&ui);
              app_render_ui(&g,&game,&ui);
              const char*audit_state=bottom?"help-bottom":"help-top";
              char filename[192],path[PATH_MAX];
              snprintf(filename,sizeof(filename),"audit-%dx%d-%s-%s-%s.bmp",
                       g.width,g.height,audit_state,language_name(ui.language),
                       ui.dark_theme?"dark":"light");
              if(!path_join(path,sizeof(path),screenshot_dir,filename,'/')||
                 !save_frame(&g,path)){
                fclose(manifest);app_shutdown(&g);return 1;
              }
              fprintf(manifest,
                      "%s\t%d\t%d\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
                      filename,g.width,g.height,audit_state,language_name(ui.language),
                      ui.dark_theme?"dark":"light","back",focus_rect.x,focus_rect.y,
                      focus_rect.w,focus_rect.h,help_scroll_px,help_scroll_max_px,
                      ui_audio_control_available(&ui)?1:0,
                      audio_control_popup_open?1:0,audio_control_pressed?1:0);
            }

      const int audit_w=1024,audit_h=768;
      const char*semantic_states[]={"settings","audio-popup","dialog-prep","about"};
      for(int language=0;language<LANG_COUNT;++language)
        for(int dark=0;dark<2;++dark)
          for(unsigned a=0;a<sizeof(semantic_states)/sizeof(semantic_states[0]);++a){
            SDL_SetWindowMinimumSize(g.win,1,1);SDL_SetWindowSize(g.win,audit_w,audit_h);
            SDL_PumpEvents();
            if(!gfx_refresh_metrics(&g)){fclose(manifest);app_shutdown(&g);return 1;}
            game=review_base;app_state_init(&ui);set_mode_params(&ui);
            ui.language=(Language)language;ui.dark_theme=dark!=0;ui.reduced_motion=true;
            ui.session_open=true;settings_open=false;ui_audio_control_cancel_interaction();
            help_scroll_reset();info_keyboard_focus=INFO_FOCUS_BACK;
            const char*focus="back";SDL_Rect focus_rect={0,0,0,0};
            const char*audit_state=semantic_states[a];

            if(!strcmp(audit_state,"settings")){
              ui.screen=APP_SCREEN_SETTINGS;ui.prev_screen=SCR_PLAY;
              ui.pause_reasons=PAUSE_MODAL;settings_open=true;
              audio_control_popup_open=true;audio_control_pressed=true;
              audio_control_pressed_at_ms=now_ms();
              settings_keyboard_focus=SETTINGS_FOCUS_AUTO_NOTES;
              SettingsPanelLayout p=ui_settings_panel_layout(&g);
              focus="auto-notes";
              focus_rect=ui_settings_focus_rect(p,settings_keyboard_focus);
            }else if(!strcmp(audit_state,"audio-popup")){
              ui.screen=SCR_TITLE;audio_control_popup_open=true;
              audio_set_enabled(true);audio_set_music_muted(true);
              audio_set_fx_muted(false);
              AudioControlGeometry audio_geo=ui_audio_control_geometry(&g,&ui);
              focus="audio-music";focus_rect=sdl_rect(audio_geo.music);
            }else if(!strcmp(audit_state,"dialog-prep")){
              ui.screen=SCR_TITLE;audio_control_popup_open=true;
              audio_control_pressed=true;audio_control_pressed_at_ms=now_ms();
              audio_set_enabled(true);
              AudioControlGeometry audio_geo=ui_audio_control_geometry(&g,&ui);
              focus="audio-button";focus_rect=sdl_rect(audio_geo.button);
              app_render_ui(&g,&game,&ui);
              SDL_RenderPresent(g.ren);
              ui_audio_control_cancel_interaction();
              app_frame(&g,&game,&ui);
            }else{
              ui.screen=SCR_ABOUT;info_keyboard_focus=INFO_FOCUS_LINK_2;
              AppGeometry geometry;
              if(!get_geometry(&g,&ui,&geometry)){
                fclose(manifest);app_shutdown(&g);return 1;
              }
              focus="about-support";focus_rect=sdl_rect(geometry.about_links[2]);
            }

            if(strcmp(audit_state,"dialog-prep"))
              app_render_ui(&g,&game,&ui);
            char filename[192],path[PATH_MAX];
            snprintf(filename,sizeof(filename),"audit-%dx%d-%s-%s-%s.bmp",
                     g.width,g.height,audit_state,language_name(ui.language),
                     ui.dark_theme?"dark":"light");
            if(!path_join(path,sizeof(path),screenshot_dir,filename,'/')||
               !save_frame(&g,path)){
              fclose(manifest);app_shutdown(&g);return 1;
            }
            fprintf(manifest,
                    "%s\t%d\t%d\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
                    filename,g.width,g.height,audit_state,language_name(ui.language),
                    ui.dark_theme?"dark":"light",focus,focus_rect.x,focus_rect.y,
                    focus_rect.w,focus_rect.h,help_scroll_px,help_scroll_max_px,
                    ui_audio_control_available(&ui)?1:0,
                    audio_control_popup_open?1:0,audio_control_pressed?1:0);
          }

      /* Keep unit-3 transient controls in the actual screenshot acceptance
         matrix; these frames do not enter canonical public artwork. */
      for (int language=0;language<LANG_COUNT;++language)
        for (int dark=0;dark<2;++dark)
          for (int case_index=0;case_index<2;++case_index) {
            SDL_SetWindowMinimumSize(g.win,1,1);
            SDL_SetWindowSize(g.win,360,640);
            SDL_PumpEvents();
            if (!gfx_refresh_metrics(&g)) {
              fclose(manifest);app_shutdown(&g);return 1;
            }
            game=review_base;
            app_state_init(&ui);
            set_mode_params(&ui);
            ui.screen=SCR_PLAY;
            ui.session_open=true;
            ui.has_session=true;
            ui.mode=MODE_TIME;
            set_mode_params(&ui);
            ui.language=(Language)language;
            ui.dark_theme=dark!=0;
            ui.reduced_motion=true;
            settings_open=false;
            ui_audio_control_cancel_interaction();
            ui_more_open=false;
            ui_more_modal_owned=false;
            free(games_browser.rows);
            memset(&games_browser,0,sizeof(games_browser));
            games_browser_window=&g;
            const char *state=case_index==0?"more":"games-paging";
            const char *focus=case_index==0?"more-hint":"games-next-page";
            SDL_Rect focus_rect={0,0,0,0};

            if (case_index==0) {
              AppGeometry geometry;
              if (!get_geometry(&g,&ui,&geometry)) {
                fclose(manifest);app_shutdown(&g);return 1;
              }
              ui_more_open_panel(&ui);
              if (!ui_more_open || (ui.pause_reasons&PAUSE_MODAL)==0) {
                fclose(manifest);app_shutdown(&g);return 1;
              }
              ui_more_focus=MORE_HINT;
              focus_rect=sdl_rect(geometry.more_items[MORE_HINT]);
            } else {
              ui.screen=APP_SCREEN_GAMES;
              GamesBrowserLayout layout=games_browser_layout(&g);
              for (int i=0;i<layout.visible+1;++i) {
                GameLibraryEntry entry={0};
                entry.id=(GameAttemptId){1,(uint64_t)i+100};
                entry.status=STORE_OK;
                entry.kind=GAME_RECORD_EXACT;
                entry.result.status=SESSION_ACTIVE;
                entry.result.mode=MODE_CLASSIC;
                entry.result.difficulty=DIFFICULTY_MEDIUM;
                if (!games_browser_push(&entry,false)) {
                  fclose(manifest);app_shutdown(&g);return 1;
                }
              }
              games_browser.selected=0;
              games_browser.focus=6;
              if (!games_browser_page_enabled(&g,1) ||
                  games_browser_page_enabled(&g,-1)) {
                fclose(manifest);app_shutdown(&g);return 1;
              }
              focus_rect=layout.page_next;
            }
            /* Mirror normal gameplay's render-and-present path instead of
               inspecting an unpresented transient frame on some SDL backends. */
            app_frame(&g,&game,&ui);
            char filename[192],path[PATH_MAX];
            snprintf(filename,sizeof(filename),
                     "audit-%dx%d-%s-%s-%s.bmp",g.width,g.height,
                     state,language_name(ui.language),
                     ui.dark_theme?"dark":"light");
            if (!path_join(path,sizeof(path),screenshot_dir,filename,'/') ||
                !save_frame(&g,path)) {
              fclose(manifest);app_shutdown(&g);return 1;
            }
            fprintf(manifest,
                    "%s\t%d\t%d\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
                    filename,g.width,g.height,state,
                    language_name(ui.language),ui.dark_theme?"dark":"light",
                    focus,focus_rect.x,focus_rect.y,focus_rect.w,focus_rect.h,
                    help_scroll_px,help_scroll_max_px,0,0,0);
            ui_more_close(&ui);
          }
      free(games_browser.rows);
      memset(&games_browser,0,sizeof(games_browser));
      games_browser_window=NULL;
      UI audio_policy_probe;
      app_state_init(&audio_policy_probe);
      audio_policy_probe.screen=SCR_TITLE;
      audio_policy_probe.generating=true;
      audio_control_popup_open=true;audio_control_pressed=true;
      audio_control_pressed_at_ms=now_ms();
      if(ui_audio_control_reconcile(&audio_policy_probe)||
         audio_control_popup_open||audio_control_pressed){
        fprintf(stderr,"audio control generation-overlay policy regression\n");
        fclose(manifest);app_shutdown(&g);return 1;
      }
      audio_control_popup_open=false;audio_set_music_muted(false);
      audio_set_fx_muted(false);
      fclose(manifest);settings_open=false;audio_persistence=NULL;
      printf("rendered 182 diagnostic UI review screenshots to %s\n",screenshot_dir);
    }
    app_shutdown(&g);
    return 0;
  }

  app_render_startup_splash(&g,LANG_EN);
  double profile_start_ms=wall_clock_ms();
  Persistence persistence;
  persistence_init(&persistence);
  audio_gfx=&g;audio_game=&game;audio_ui=&ui;
  startup_loading_active=true;
  audio_set_focus_paused(true);
  window_focus_guard_reset();

  bool running = true;
  int exit_status = 0;
  SDL_Event e;
  while (running) {
    renderer_recovery_sync(&g, &ui, false);
    ui_a11y_refresh(&persistence,&game,&ui,&g);
#if defined(__ANDROID__)
    if (app_suspended) {
      SDL_Event system_event;
      if (SDL_WaitEventTimeout(&system_event, 250)) {
        if (system_event.type == SDL_QUIT) {
          running=false;
          if (startup_recovery_active || startup_loading_active) exit_status=1;
        }
        else (void)ui_prepare_event(&system_event);
      }
      continue;
    }
#endif
    if(settle_terminal(&persistence,&game,&ui))g.dirty=true;
    ui_pointer_reconcile();
    int wait_ms=(g.dirty || ((startup_loading_active || startup_recovery.routing) &&
                            g.renderer_ready) ||
                            (!ui_modal.active &&
                            ((ui.screen == APP_SCREEN_GAMES &&
                               games_browser.scanning) || home_daily_scan.active || journey_home_summary.scanning)))
                    ? 0 : desktop_wait_timeout_ms(&g,&ui);
    int button_feedback_wait = ui_feedback_remaining(&ui);
    if (g.mobile_layout && g.renderer_ready &&
        now_ms()<g.surface_repaint_until_ms && wait_ms>16) wait_ms=16;
    if (button_feedback_wait > 0 &&
        (wait_ms < 0 || wait_ms > button_feedback_wait))
      wait_ms = button_feedback_wait;
    for(int have_event=ui_wait_event_timeout(&e,wait_ms);
        have_event;have_event=ui_poll_event(&e)){
      g.dirty=true;
      if (e.type != SDL_QUIT &&
          settle_terminal(&persistence, &game, &ui)) {
        ui_pointer_cancel();
        continue;
      }
      if ((startup_recovery_active || startup_loading_active) &&
          (e.type==SDL_QUIT || (e.type==SDL_KEYDOWN &&
                               e.key.keysym.sym==SDLK_ESCAPE))) {
        running=false;exit_status=1;continue;
      }
      if (e.type == SDL_QUIT) {
        if (app_suspended) { running = false; continue; }
        if ((!g.renderer_ready
                ? renderer_unavailable_safe_exit(&persistence,&game,&ui,&g)
                : request_exit(&persistence, &game, &ui, &g)))
          running = false;
        continue;
      }
      if (home_daily_scan.active &&
          (e.type == SDL_KEYDOWN || e.type == SDL_MOUSEBUTTONUP ||
           e.type == SDL_MOUSEWHEEL)) {
        if ((e.type == SDL_KEYDOWN &&
             e.key.keysym.sym == SDLK_ESCAPE) ||
            (e.type == SDL_MOUSEBUTTONUP &&
             e.button.button == SDL_BUTTON_LEFT))
          home_daily_cancel();
        continue;
      }
      if (e.type == SDL_RENDER_DEVICE_RESET ||
          e.type == SDL_RENDER_TARGETS_RESET) {
        ui_modal_invalidate();
        if (!app_restore_renderer_resources(&g, &ui))
          fprintf(stderr, "renderer resource rebuild failed: %s\n",
                  SDL_GetError());
        continue;
      }
      if (e.type == SDL_WINDOWEVENT) {
        if (window_event_changes_surface_metrics(&g,e.window.event)) {
          if (app_handle_surface_resize(&g,&ui,&e.window))
            capture_window_preferences(&persistence, &g, &ui);
          else
            fprintf(stderr, "window resize metrics unavailable: %s\n",
                    SDL_GetError());
        } else if (e.window.event == SDL_WINDOWEVENT_MOVED ||
                   e.window.event == SDL_WINDOWEVENT_MAXIMIZED ||
                   e.window.event == SDL_WINDOWEVENT_RESTORED) {
          if (app_refresh_renderer_metrics(&g, &ui)) {
            gfx_capture_restored_bounds(&g);
            capture_window_preferences(&persistence, &g, &ui);
          } else {
            fprintf(stderr, "window metrics unavailable: %s\n",
                    SDL_GetError());
          }
#if SDL_VERSION_ATLEAST(2,0,18)
        } else if (e.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED) {
          if (!app_restore_renderer_resources(&g, &ui))
            fprintf(stderr, "display-scale resource rebuild failed: %s\n",
                    SDL_GetError());
          else
            capture_window_preferences(&persistence, &g, &ui);
#endif
        } else if (e.window.event == SDL_WINDOWEVENT_EXPOSED) {
          if (g.mobile_layout) g.surface_repaint_until_ms=now_ms()+1500u;
          if (g.renderer_ready) g.dirty = true;
        } else if (ui.session_open && ui.result == RES_NONE &&
                   window_event_requires_focus_pause(&g, &e.window)) {
          if (clock_pause(&ui, PAUSE_FOCUS))
            (void)checkpoint_current_session(&persistence, &game, &ui);
        }
        if ((ui_modal.active || ui_modal_has_pending()) &&
            (window_event_changes_surface_metrics(&g,e.window.event) ||
             e.window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
             e.window.event == SDL_WINDOWEVENT_MINIMIZED ||
             e.window.event == SDL_WINDOWEVENT_HIDDEN ||
             e.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED))
          ui_modal_invalidate();
        /* Focus recovery intentionally leaves PAUSE_FOCUS set. The board stays
           hidden until the player explicitly resumes, so a stopped Time
           Attack clock cannot be used to inspect the puzzle. */
        continue;
      }
      if (!g.renderer_ready) {
        if (e.type == SDL_KEYDOWN && !e.key.repeat &&
            e.key.keysym.sym == SDLK_ESCAPE &&
            renderer_unavailable_safe_exit(&persistence,&game,&ui,&g))
          running = false;
        continue;
      }
      if (e.type == SDL_KEYDOWN) {
        InputKeySnapshot key_event = input_key_snapshot(&e.key);
        SDL_Keycode k = key_event.key;
        SDL_Keymod mod = key_event.modifiers;
        if (!key_event.repeat && input_activation_key(k) &&
            (mod & (KMOD_CTRL | KMOD_ALT | KMOD_GUI)) == 0)
          ui_keyboard_button_feedback(&g, &game, &ui);
        if (ui.screen == APP_SCREEN_GAMES) {
          (void)games_browser_key(&persistence, &game, &ui, &g,
                                  k, mod, key_event.repeat);
          continue;
        }
        InputLibraryShortcut library_shortcut =
            input_library_shortcut(k, mod, key_event.repeat);
        if (library_shortcut == INPUT_LIBRARY_SAVE) {
          if (app_play_interactions_allowed(&ui)) {
            ui_button_click();
            (void)games_browser_save_current(&persistence, &game, &ui, &g);
          }
          continue;
        }
        if (library_shortcut == INPUT_LIBRARY_OPEN) {
          if (ui.screen == SCR_TITLE ||
              (ui.screen == SCR_PLAY && ui.session_open &&
               ui.result == RES_NONE &&
               (ui.pause_reasons & (PAUSE_FOCUS | PAUSE_END | PAUSE_HOME)) == 0)) {
            ui_button_click();
            (void)games_browser_open(&persistence, &game, &ui, &g);
          }
          continue;
        }
        if (persistence_has_save_error(&persistence) && k == SDLK_r) {
          ui_button_click();
          (void)persistence_retry_current(&persistence, &game, &ui);
          continue;
        }
        if (open_global_info_key(&persistence, &game, &ui, k))
          continue;
        if (k == SDLK_l) {
          ui_button_click();
          home_cycle_language(&persistence, &ui, 1);
          continue;
        }
        if (ui.screen == SCR_TITLE) {
          if (k == SDLK_ESCAPE) {
            if (request_exit(&persistence, &game, &ui, &g))
              running = false;
          }
          else if (k == SDLK_TAB)
            home_move_focus(&ui, (mod & KMOD_SHIFT) ? -1 : 1);
          else if (k == SDLK_LEFT) {
            if (home_focus == HOME_FOCUS_LANGUAGE) {
              ui_button_click();
              home_cycle_language(&persistence, &ui, -1);
            } else if (home_focus == HOME_FOCUS_MODE) {
              ui_button_click();
              home_cycle_mode(&persistence, &ui, -1);
            } else if (home_focus == HOME_FOCUS_DIFFICULTY) {
              ui_button_click();
              home_cycle_difficulty(&persistence, &ui, -1);
            } else {
              home_move_focus(&ui, -1);
            }
          } else if (k == SDLK_RIGHT) {
            if (home_focus == HOME_FOCUS_LANGUAGE) {
              ui_button_click();
              home_cycle_language(&persistence, &ui, 1);
            } else if (home_focus == HOME_FOCUS_MODE) {
              ui_button_click();
              home_cycle_mode(&persistence, &ui, 1);
            } else if (home_focus == HOME_FOCUS_DIFFICULTY) {
              ui_button_click();
              home_cycle_difficulty(&persistence, &ui, 1);
            } else {
              home_move_focus(&ui, 1);
            }
          } else if (k == SDLK_UP)
            home_move_focus(&ui, -1);
          else if (k == SDLK_DOWN)
            home_move_focus(&ui, 1);
          else if (input_activation_key(k))
            home_activate(&persistence, &game, &ui, &g, &running);
          else if (k == SDLK_c && ui.has_session) {
            ui_button_click();
            victory_animation_reset();
            restore_saved_session(&persistence, &game, &ui, false);
          } else if (k == SDLK_d) {
            ui_button_click();
            home_daily_game(&persistence, &game, &ui, &g);
          } else if (k == SDLK_t) {
            ui_button_click();
            ui.dark_theme = !ui.dark_theme;
            (void)save_preferences(&persistence, &ui);
          } else if (k == SDLK_m) {
            ui_button_click();
            home_cycle_mode(&persistence, &ui, 1);
          }
          continue;
        }
        if (ui.screen == SCR_HELP || ui.screen == SCR_ABOUT) {
          if (k == SDLK_ESCAPE) {
            ui_button_click();
            return_from_info(&persistence, &game, &ui);
          } else if (ui_info_scroll_enabled(&g,&ui) &&
                     (k == SDLK_UP || k == SDLK_DOWN ||
                      k == SDLK_PAGEUP || k == SDLK_PAGEDOWN ||
                      k == SDLK_HOME || k == SDLK_END)) {
            if(k==SDLK_HOME)help_scroll_set(0);
            else if(k==SDLK_END)help_scroll_set(help_scroll_max_px);
            else if(k==SDLK_PAGEUP)help_scroll_by(-220);
            else if(k==SDLK_PAGEDOWN)help_scroll_by(220);
            else help_scroll_by(k==SDLK_UP?-44:44);
          } else if (k == SDLK_TAB) {
            info_move_focus(&ui,(mod&KMOD_SHIFT)?-1:1);
          } else if (ui.screen == SCR_ABOUT &&
                     (k == SDLK_LEFT || k == SDLK_RIGHT ||
                      k == SDLK_UP || k == SDLK_DOWN)) {
            int direction=(k==SDLK_LEFT||k==SDLK_UP)?-1:1;
            info_move_focus(&ui,direction);
          } else if (input_activation_key(k)) {
            (void)activate_info_focus(&persistence,&game,&ui,&g);
          } else if (ui.screen == SCR_ABOUT) {
            if (k == SDLK_1 || k == SDLK_KP_1)
              open_about_url(&g, &game, &ui, 0);
            else if (k == SDLK_2 || k == SDLK_KP_2)
              open_about_url(&g, &game, &ui, 1);

          }
          continue;
        }
        if (ui.screen == SCR_END) {
          if (k == SDLK_ESCAPE) {
            ui_button_click();victory_animation_reset();go_home_checked(&persistence,&game,&ui,&g);
          } else if (k == SDLK_TAB || k == SDLK_LEFT || k == SDLK_RIGHT ||
                     k == SDLK_UP || k == SDLK_DOWN) {
            int direction=(k==SDLK_LEFT||k==SDLK_UP||(k==SDLK_TAB&&(mod&KMOD_SHIFT)))?-1:1;
            result_keyboard_focus=input_focus_step(result_keyboard_focus,2,direction);
          } else if (input_activation_key(k)) {
            activate_result_focus(&persistence,&game,&ui,&g);
          }
          continue;
        }
        if (ui.pause_reasons) {
          if ((ui.pause_reasons & PAUSE_USER_VISIBLE) &&
              (k == SDLK_TAB || k == SDLK_LEFT || k == SDLK_RIGHT ||
               k == SDLK_UP || k == SDLK_DOWN)) {
            int direction=(k==SDLK_LEFT||k==SDLK_UP||(k==SDLK_TAB&&(mod&KMOD_SHIFT)))?-1:1;
            pause_keyboard_focus=input_focus_step(pause_keyboard_focus,2,direction);
          } else if ((ui.pause_reasons & PAUSE_USER_VISIBLE) && input_activation_key(k)) {
            activate_pause_focus(&persistence,&game,&ui,&g);
          } else if ((ui.pause_reasons & PAUSE_USER_VISIBLE) && k == SDLK_p) {
            pause_keyboard_focus=0;activate_pause_focus(&persistence,&game,&ui,&g);
          } else if (k == SDLK_ESCAPE) {
            ui_button_click();go_home_checked(&persistence,&game,&ui,&g);
          }
          continue;
        }

        bool shifted = (mod & KMOD_SHIFT) != 0;
        int r = ui.sel_r, c = ui.sel_c;
        InputPlayShortcut play_shortcut = (g.mobile_layout || g.width < 640) &&
                hint_panel_interactive(&ui) ? INPUT_PLAY_NONE :
                input_play_shortcut(k, mod);
        if (play_shortcut == INPUT_PLAY_UNDO ||
            play_shortcut == INPUT_PLAY_REDO) {
          AppActionKind kind = play_shortcut == INPUT_PLAY_REDO
                                   ? APP_ACTION_REDO
                                   : APP_ACTION_UNDO;
          ui_button_click();
          if (apply_history_action(&game, &ui, kind)) {
            clear_hint_preview(&ui);
            (void)stage_current_session(&persistence, &game, &ui);
          }
          continue;
        }
        if (play_shortcut == INPUT_PLAY_VERIFY) {
          ui_button_click();
          verify_current_entries(&persistence, &game, &ui);
          continue;
        }
        if (hint_panel_interactive(&ui)) {
          if (k == SDLK_TAB) {
            hint_move_focus(&ui, shifted ? -1 : 1);
            continue;
          }
          if (input_activation_key(k)) {
            (void)activate_hint_focus(&persistence, &game, &ui);
            continue;
          }
          if (k == SDLK_ESCAPE) {
            ui_button_click();
            clear_hint_preview(&ui);
            continue;
          }
          if (k == SDLK_h && shifted) {
            ui_button_click();
            (void)reveal_selected_cell(&persistence, &game, &ui);
            continue;
          }
          if (k == SDLK_h) {
            ui_button_click();
            if (ui.hint_preview.status == HUMAN_HINT_LOGICAL)
              (void)apply_current_logic_hint(&persistence, &game, &ui);
            else if (ui.hint_preview.status == HUMAN_HINT_INVALID ||
                     ui.hint_preview.status == HUMAN_HINT_STALLED)
              verify_current_entries(&persistence, &game, &ui);
            continue;
          }
        }
        if ((g.mobile_layout || g.width < 640) && hint_panel_interactive(&ui)) continue;
        if (k == SDLK_TAB) {
          play_move_focus(&game, &ui, shifted ? -1 : 1);
          continue;
        }
        if (input_activation_key(k) && play_keyboard_focus >= 0) {
          if (activate_play_focus(&persistence, &game, &ui, &g)) continue;
        }
        if (k == SDLK_ESCAPE) {
          ui_button_click();
          go_home_checked(&persistence, &game, &ui, &g);
        } else if (k == SDLK_UP || k == SDLK_w) {
          play_keyboard_focus=-1;ui.sel_r = (ui.sel_r + 8) % 9;
        } else if (k == SDLK_DOWN || k == SDLK_s) {
          play_keyboard_focus=-1;ui.sel_r = (ui.sel_r + 1) % 9;
        } else if (k == SDLK_LEFT || k == SDLK_a) {
          play_keyboard_focus=-1;ui.sel_c = (ui.sel_c + 8) % 9;
        } else if (k == SDLK_RIGHT || k == SDLK_d) {
          play_keyboard_focus=-1;ui.sel_c = (ui.sel_c + 1) % 9;
        }
        else if (k == SDLK_p) {
          ui_button_click();
          pause_keyboard_focus=0;
          clock_pause(&ui, PAUSE_MANUAL);
          (void)checkpoint_current_session(&persistence, &game, &ui);
        } else if (k == SDLK_t) {
          ui_button_click();
          ui.dark_theme = !ui.dark_theme;
          (void)save_preferences(&persistence, &ui);
        } else if (k == SDLK_n && shifted) {
          ui_button_click();
          ui.auto_remove_peer_notes = !ui.auto_remove_peer_notes;
          show_toast(&ui, tr(ui.language, ui.auto_remove_peer_notes
                                            ? T_AUTO_NOTES_ON
                                            : T_AUTO_NOTES_OFF));
          (void)save_preferences(&persistence, &ui);
        } else if (k == SDLK_n) {
          ui_button_click();
          ui.notes_mode = !ui.notes_mode;
          show_toast(&ui,
                     tr(ui.language, ui.notes_mode ? T_NOTES_ON : T_NOTES_OFF));
          (void)stage_current_session(&persistence, &game, &ui);
        } else if (k == SDLK_m) {
          ui_button_click();
          ui.strict_mode = !ui.strict_mode;
          show_toast(&ui,
                     tr(ui.language, ui.strict_mode ? T_STRICT : T_FREE));
          (void)save_preferences(&persistence, &ui);
          (void)stage_current_session(&persistence, &game, &ui);
        } else if (k == SDLK_h) {
          ui_button_click();
          (void)prepare_hint_preview(&game, &ui);
          if(ui.hint_preview_active)hint_focus_reset(&ui);
        } else {
          int value = input_digit_value(k, key_event.scancode);
          if (k == SDLK_DELETE || k == SDLK_BACKSPACE || value == 0) {
            if (apply_player_input(&game, &ui, r, c, 0, false)) {
              clear_hint_preview(&ui);
              (void)stage_current_session(&persistence, &game, &ui);
            }
          } else if (value >= 1 && value <= 9 &&
                     apply_player_input(&game, &ui, r, c, value,
                                        ui.notes_mode || shifted)) {
            clear_hint_preview(&ui);
            (void)stage_current_session(&persistence, &game, &ui);
          }
        }
        continue;
      }

      if (e.type == SDL_MOUSEWHEEL && ui.screen == APP_SCREEN_GAMES) {
        int direction = e.wheel.y;
        if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
          direction = -direction;
        games_browser_wheel(&persistence, &g, direction);
        continue;
      }
      if (e.type == SDL_MOUSEWHEEL && ui_info_scroll_enabled(&g,&ui)) {
        int64_t wheel=e.wheel.y;
        if(e.wheel.direction==SDL_MOUSEWHEEL_FLIPPED)wheel=-wheel;
        help_scroll_by(-wheel*48);
        continue;
      }

      if (e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP) {
        int x = e.button.x, y = e.button.y;
        bool left = input_mouse_button_is_primary(e.button.button);
        bool right = e.button.button == SDL_BUTTON_RIGHT;
        if ((!left && !right) || (e.type == SDL_MOUSEBUTTONUP && !left)) continue;
        if (ui.screen == APP_SCREEN_GAMES) {
          if (left)
            (void)games_browser_click(&persistence, &game, &ui, &g, x, y);
          continue;
        }
        if (left && storage_retry_hit(&g, &ui, x, y)) {
          play_keyboard_focus=PLAY_FOCUS_SAVE_RETRY;
          ui_button_click();
          (void)persistence_retry_current(&persistence, &game, &ui);
          continue;
        }
        if (left && hint_panel_interactive(&ui)) {
          if (hint_apply_hit(&g, &ui, x, y)) {
            hint_keyboard_focus=HINT_FOCUS_PRIMARY;
            ui_button_click();
            (void)apply_current_logic_hint(&persistence, &game, &ui);
            continue;
          }
          if (hint_verify_hit(&g, &ui, x, y)) {
            hint_keyboard_focus=HINT_FOCUS_PRIMARY;
            ui_button_click();
            verify_current_entries(&persistence, &game, &ui);
            continue;
          }
          if (hint_reveal_hit(&g, &ui, x, y)) {
            hint_keyboard_focus=HINT_FOCUS_REVEAL;
            ui_button_click();
            (void)reveal_selected_cell(&persistence, &game, &ui);
            continue;
          }
          if (hint_cancel_hit(&g, &ui, x, y)) {
            hint_keyboard_focus=HINT_FOCUS_CANCEL;
            ui_button_click();
            clear_hint_preview(&ui);
            continue;
          }
          if (hint_panel_blocks_point(&g, &ui, x, y))
            continue;
        }
        /* In compact mode the hint card covers the board. Neither primary
           nor right-click may edit an obscured cell behind that card. */
        if (hint_panel_blocks_point(&g, &ui, x, y)) continue;
        if (point_in(language_rect(&g, &ui), x, y)) {
          if (!left) continue;
          for (int language = 0; language < LANG_COUNT; ++language) {
            if (point_in(language_segment(&g, &ui, language), x, y)) {
              ui_button_click();
              home_set_language(&persistence, &ui, (Language)language);
              if (ui.screen == SCR_TITLE) home_focus = HOME_FOCUS_LANGUAGE;
              break;
            }
          }
          continue;
        }
        if (ui.screen == SCR_TITLE) {
          if (!left) continue;
          AppGeometry a;
          if (!get_geometry(&g, &ui, &a)) continue;
          bool handled = false;
          for (int i = 0; i < GEOMETRY_HOME_SEGMENT_COUNT; ++i) {
            if (point_in(sdl_rect(a.home_mode[i]), x, y)) {
              ui_button_click();
              home_focus = HOME_FOCUS_MODE;
              home_set_mode(&persistence, &ui, (Mode)i);
              handled = true;
              break;
            }
          }
          if (handled) continue;
          for (int i = 0; i < GEOMETRY_HOME_SEGMENT_COUNT; ++i) {
            if (point_in(sdl_rect(a.home_difficulty[i]), x, y)) {
              ui_button_click();
              home_focus = HOME_FOCUS_DIFFICULTY;
              home_set_difficulty(&persistence, &ui, (GameDifficulty)i);
              handled = true;
              break;
            }
          }
          if (handled) continue;
          if (point_in(sdl_rect(a.home_primary[0]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_NEW;
            home_new_game(&persistence, &game, &ui, &g);
          } else if (point_in(sdl_rect(a.home_primary[1]), x, y) &&
                     ui.has_session) {
            ui_button_click();
            home_focus = HOME_FOCUS_CONTINUE;
            victory_animation_reset();
            restore_saved_session(&persistence, &game, &ui, journey_continue_daily(&persistence));
          } else if (point_in(sdl_rect(a.home_primary[2]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_DAILY;
            home_daily_game(&persistence, &game, &ui, &g);
          } else if (point_in(home_collection_rect(&a,true), x, y)) {
            home_focus=HOME_FOCUS_JOURNEY;home_activate(&persistence,&game,&ui,&g,&running);
          } else if (point_in(home_collection_rect(&a,false), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_GAMES;
            (void)games_browser_open(&persistence, &game, &ui, &g);
          } else if (point_in(sdl_rect(a.home_secondary[1]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_HELP;
            info_focus_reset();
            (void)app_open_aux(&ui, SCR_HELP);
          } else if (point_in(sdl_rect(a.home_secondary[2]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_ABOUT;
            info_focus_reset();
            (void)app_open_aux(&ui, SCR_ABOUT);
          } else if (point_in(sdl_rect(a.home_secondary[3]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_SETTINGS;
            ui_settings_open(&persistence, &game, &ui);
          } else if (point_in(sdl_rect(a.home_secondary[4]), x, y)) {
            ui_button_click();
            home_focus = HOME_FOCUS_QUIT;
            if (request_exit(&persistence, &game, &ui, &g))
              running = false;
          }
          continue;
        }
        if (ui.screen == SCR_END) {
          if (!left) continue;
          AppGeometry a;
          if (!get_geometry(&g, &ui, &a)) continue;
          if (point_in(sdl_rect(a.end_buttons[0]), x, y)) {
            result_keyboard_focus=0;
            ui_button_click();
            victory_animation_reset();
            if (ui.result == RES_WIN) {
              new_game_requested(&persistence,&game,&ui,&g);
            } else {
              restart_requested(&persistence,&game,&ui,&g);
            }
          } else if (point_in(sdl_rect(a.end_buttons[1]), x, y)) {
            result_keyboard_focus=1;
            ui_button_click();
            victory_animation_reset();
            go_home_checked(&persistence, &game, &ui, &g);
          }
          continue;
        }
        if (ui.screen == SCR_HELP || ui.screen == SCR_ABOUT) {
          if (!left) continue;
          AppGeometry a;
          if (!get_geometry(&g, &ui, &a)) continue;
          if (point_in(ui_info_scroll_rect(&g,&ui,false),x,y)) {
            help_scroll_by(-180);continue;
          }
          if (point_in(ui_info_scroll_rect(&g,&ui,true),x,y)) {
            help_scroll_by(180);continue;
          }
          if (ui.screen == SCR_ABOUT) {
            bool opened = false;
            for (int i = 0; i < 2; ++i) {
              if (point_in(ui_info_link_rect(&g,&ui,i), x, y)) {
                info_keyboard_focus=INFO_FOCUS_LINK_0+i;
                open_about_url(&g, &game, &ui, i);
                opened = true;
                break;
              }
            }
            if (opened) continue;
          }
          if (point_in(back_rect(&g, &ui), x, y)) {
            info_keyboard_focus=INFO_FOCUS_BACK;
            ui_button_click();
            return_from_info(&persistence, &game, &ui);
          }
          continue;
        }
        if (ui.pause_reasons) {
          if (left && (ui.pause_reasons & PAUSE_USER_VISIBLE)) {
            AppGeometry a;
            if (get_geometry(&g, &ui, &a)) {
              if (point_in(sdl_rect(a.pause_buttons[0]), x, y)) {
                pause_keyboard_focus=0;
                ui_button_click();
                if (resume_user_pause(&ui))
                  (void)checkpoint_current_session(&persistence, &game, &ui);
              } else if (point_in(sdl_rect(a.pause_buttons[1]), x, y)) {
                pause_keyboard_focus=1;
                ui_button_click();
                go_home_checked(&persistence, &game, &ui, &g);
              }
            }
          }
          continue;
        }

        Layout layout = compute_layout(&g, ui.mode);
        int gx = layout.board.x, gy = layout.board.y, side = layout.board.w;
        int cell = side / 9;
        if (side <= 0 || cell <= 0) continue;
        if (x >= gx && x < gx + side && y >= gy && y < gy + side) {
          if (e.type != SDL_MOUSEBUTTONDOWN) continue;
          play_keyboard_focus=-1;
          int c = (x - gx) / cell, r = (y - gy) / cell;
          ui.sel_r = r;
          ui.sel_c = c;
          if (ui_touch_board_tap) ui_android_haptic();
          int index = IDX(r, c);
          if (!game.fixed[index]) {
            int lx = x - (gx + c * cell), ly = y - (gy + r * cell);
            int sub = cell / 3;
            if (sub <= 0) continue;
            int column = lx / sub, row = ly / sub;
            if (column < 0) column = 0;
            if (row < 0) row = 0;
            if (column > 2) column = 2;
            if (row > 2) row = 2;
            int value = row * 3 + column + 1;
            if (!ui_touch_board_tap && (right || ui.notes_mode) &&
                apply_player_input(&game, &ui, r, c, value, true)) {
              clear_hint_preview(&ui);
              (void)stage_current_session(&persistence, &game, &ui);
            }
          }
        } else {
          if (!left) continue;
          if (layout.model.play_compact) {
            const int focus[] = {
              PLAY_FOCUS_MENU,PLAY_FOCUS_PAUSE,PLAY_FOCUS_SAVE,PLAY_FOCUS_MORE,
              PLAY_FOCUS_UNDO,PLAY_FOCUS_REDO,PLAY_FOCUS_CLEAR,PLAY_FOCUS_NOTES,
              PLAY_FOCUS_STRICT
            };
            for (size_t index=0;index<sizeof(focus)/sizeof(focus[0]);++index) {
              if (play_focus_enabled(&game,&ui,focus[index]) &&
                  point_in(play_focus_rect(&g,&ui,focus[index]),x,y)) {
                play_keyboard_focus=focus[index];
                (void)activate_play_focus(&persistence,&game,&ui,&g);
                break;
              }
            }
            /* The palette is still an immediate primary click target after
               the semantic compact toolbar and editor controls. */
            for (int number=1;number<=9;++number) {
              SDL_Rect rect=sdl_rect(layout.model.palette[number-1]);
              if (!point_in(rect,x,y)) continue;
              play_keyboard_focus=PLAY_FOCUS_NUMBER_1+number-1;
              if (play_focus_enabled(&game,&ui,play_keyboard_focus))
                (void)activate_play_focus(&persistence,&game,&ui,&g);
              break;
            }
            continue;
          }
          SidebarRects controls;
          compute_sidebar_rects(&layout, &controls);
          if (layout.model.hud_count > 4 &&
              point_in(sdl_rect(layout.model.hud[4]), x, y)) {
            play_keyboard_focus=PLAY_FOCUS_STRICT;
            ui_button_click();
            ui.strict_mode = !ui.strict_mode;
            show_toast(&ui,
                       tr(ui.language, ui.strict_mode ? T_STRICT : T_FREE));
            (void)save_preferences(&persistence, &ui);
            (void)stage_current_session(&persistence, &game, &ui);
          } else if (point_in(controls.btn[PLAY_ACTION_MENU], x, y)) {
            SDL_Rect menu_rect, pause_rect, save_rect;
            menu_pause_save_rects(controls.btn[PLAY_ACTION_MENU],
                                  &menu_rect, &pause_rect, &save_rect);
            if (point_in(menu_rect, x, y)) {
              play_keyboard_focus=PLAY_FOCUS_MENU;
              ui_button_click();
              go_home_checked(&persistence, &game, &ui, &g);
            } else if (point_in(pause_rect, x, y)) {
              play_keyboard_focus=PLAY_FOCUS_PAUSE;
              ui_button_click();
              pause_keyboard_focus=0;
              clock_pause(&ui, PAUSE_MANUAL);
              (void)checkpoint_current_session(&persistence, &game, &ui);
            } else if (point_in(save_rect, x, y)) {
              play_keyboard_focus=PLAY_FOCUS_SAVE;
              ui_button_click();
              (void)games_browser_save_current(&persistence, &game, &ui, &g);
            }
          } else if (point_in(controls.btn[PLAY_ACTION_PAUSE], x, y)) {
            SDL_Rect undo_rect, redo_rect;
            undo_redo_rects(controls.btn[PLAY_ACTION_PAUSE],
                            &undo_rect, &redo_rect);
            bool undo_hit=point_in(undo_rect,x,y);
            AppActionKind kind = undo_hit ? APP_ACTION_UNDO : APP_ACTION_REDO;
            play_keyboard_focus=undo_hit?PLAY_FOCUS_UNDO:PLAY_FOCUS_REDO;
            ui_button_click();
            if (apply_history_action(&game, &ui, kind)) {
              clear_hint_preview(&ui);
              (void)stage_current_session(&persistence, &game, &ui);
            }
          } else if (point_in(controls.btn[PLAY_ACTION_RESTART], x, y)) {
            SDL_Rect restart_rect, clear_rect;
            restart_clear_rects(controls.btn[PLAY_ACTION_RESTART],
                                &restart_rect, &clear_rect);
            bool clear_hit=point_in(clear_rect,x,y);
            play_keyboard_focus=clear_hit?PLAY_FOCUS_CLEAR:PLAY_FOCUS_RESTART;
            ui_button_click();
            if (clear_hit) {
              if (clear_selected_available(&game, &ui)) {
                if (apply_player_input(&game, &ui, ui.sel_r, ui.sel_c, 0,
                                       false)) {
                  clear_hint_preview(&ui);
                  (void)stage_current_session(&persistence, &game, &ui);
                }
              } else {
                audio_play_effect(AUDIO_EFFECT_BLOCKED);
              }
            } else if (point_in(restart_rect, x, y)) {
              restart_requested(&persistence,&game,&ui,&g);
            }
          } else if (point_in(controls.btn[PLAY_ACTION_HINT], x, y)) {
            play_keyboard_focus=PLAY_FOCUS_HINT;
            ui_button_click();
            (void)prepare_hint_preview(&game, &ui);
            if(ui.hint_preview_active)hint_focus_reset(&ui);
          } else if (point_in(controls.btn[PLAY_ACTION_NOTES], x, y)) {
            play_keyboard_focus=PLAY_FOCUS_NOTES;
            ui_button_click();
            ui.notes_mode = !ui.notes_mode;
            show_toast(&ui,
                       tr(ui.language, ui.notes_mode ? T_NOTES_ON : T_NOTES_OFF));
            (void)stage_current_session(&persistence, &game, &ui);
          } else if (point_in(controls.btn[PLAY_ACTION_VERIFY], x, y)) {
            play_keyboard_focus=PLAY_FOCUS_VERIFY;
            ui_button_click();
            verify_current_entries(&persistence, &game, &ui);
          } else {
            SDL_Rect settings_rect=controls.btn[PLAY_ACTION_AUDIO];
            AudioControlGeometry audio_geo=
                geometry_audio_control(g.width,g.height,&layout.model,true);
            settings_rect.w=audio_geo.button.x-4-settings_rect.x;
            if (point_in(settings_rect, x, y)) {
              play_keyboard_focus=PLAY_FOCUS_SETTINGS;
              ui_button_click();
              ui_settings_open(&persistence, &game, &ui);
            } else if (point_in(controls.btn[PLAY_ACTION_HELP], x, y)) {
              play_keyboard_focus=PLAY_FOCUS_HELP;
              ui_button_click();
              info_focus_reset();
              open_info_from_play(&persistence, &game, &ui, SCR_HELP);
            } else {
              for (int number = 1; number <= 9; ++number) {
              if (point_in(controls.pal[number - 1], x, y)) {
                play_keyboard_focus=PLAY_FOCUS_NUMBER_1+number-1;
                if (!palette_number_complete(&game, ui.mode, number)) {
                  if (apply_player_input(&game, &ui, ui.sel_r, ui.sel_c, number,
                                         ui.notes_mode)) {
                    clear_hint_preview(&ui);
                    (void)stage_current_session(&persistence, &game, &ui);
                  }
                } else {
                  audio_play_effect(AUDIO_EFFECT_BLOCKED);
                }
                  break;
                }
              }
            }
          }
        }
      }
    }

    /* Semantic commands wait behind queued lifecycle, resize and pointer
       events, then revalidate against the current native screen/attempt. */
    (void)ui_a11y_dispatch(&persistence,&game,&ui,&g,&running);
    if (!running) break;

    /* Consume one modal choice only after queued lifecycle/window events. */
    AppModalResult modal_result;
    if (ui_modal_take_result(&modal_result)) {
      startup_recovery_dispatch(&persistence,&ui,&g,&modal_result);
      if (modal_result.resolution==APP_MODAL_CHOSEN && modal_result.button>0 &&
          app_modal_binding_equal(modal_result.binding,ui_modal_current_binding(&persistence,&ui)) &&
          (modal_result.action==APP_MODAL_JOURNEY_HOME || modal_result.action==APP_MODAL_JOURNEY_EXIT)) {
        bool ok=modal_result.button==1
          ? games_browser_save_hot(&persistence,ui.is_daily)
          : journey_interrupt_slot(&persistence,&ui,ui.is_daily);
        if(ok)ok=persistence_flush(&persistence);
        if(ok) {
          if(modal_result.action==APP_MODAL_JOURNEY_EXIT)running=false;
          else go_home(&persistence,&game,&ui);
        }else (void)ui_modal_message(&g,&ui,T_STORAGE_ERROR,T_SAVE_FAILED);
      }
      journey_switch_dispatch(&persistence,&game,&ui,&g,&modal_result);

      AppModalBinding current = ui_modal_dispatch_binding(
          &persistence, &ui, modal_result.action);
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          app_modal_binding_equal(modal_result.binding, current) &&
          modal_result.action == APP_MODAL_EXIT) {
        if (modal_result.button == 2) {
          running = false;  /* Explicit Discard only. */
        } else if (modal_result.button == 1) {
          if (persistence_retry_current(&persistence, &game, &ui)) {
            /* After recovery, a started attempt still needs its explicit
               Save/Abandon/Cancel decision rather than an implicit exit. */
            if (request_exit(&persistence, &game, &ui, &g)) running = false;
          } else {
            (void)ui_modal_open_exit(&persistence, &ui, &g);
          }
        }
      } else if (modal_result.resolution == APP_MODAL_CHOSEN &&
                 app_modal_binding_equal(modal_result.binding, current) &&
                 modal_result.action == APP_MODAL_HOME &&
                 modal_result.button == 1) {
        bool saved = persistence_retry_current(&persistence, &game, &ui);
        if (save_policy_transition_ready(&persistence.save_policy, saved))
          go_home(&persistence, &game, &ui);
        else
          (void)ui_modal_open_home(&persistence, &ui, &g);
      }
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          modal_result.action == APP_MODAL_RECOVER_RECORD &&
          modal_result.button == 1 &&
          app_modal_binding_equal(modal_result.binding, current))
        (void)games_browser_recover_confirmed(&persistence, &game, &ui,
                                              &g, modal_result.binding);
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          modal_result.action == APP_MODAL_REPLAY &&
          modal_result.button == 1 &&
          app_modal_binding_equal(modal_result.binding, current))
        (void)games_browser_replay_confirmed(&persistence, &game, &ui,
                                             &g, modal_result.binding,false);
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          modal_result.action == APP_MODAL_REPLAY_CONFLICT &&
          modal_result.button == 1 &&
          app_modal_binding_equal(modal_result.binding, current))
        (void)games_browser_pending_accepted(&persistence, &game, &ui,
                                             &g, modal_result.binding);
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          app_modal_binding_equal(modal_result.binding,current) &&
          (modal_result.action == APP_MODAL_REPLAY_CHECKPOINT ||
           modal_result.action == APP_MODAL_REPLAY_KEEP ||
           modal_result.action == APP_MODAL_REPLAY_RETAIN_RETRY ||
           modal_result.action == APP_MODAL_REPLAY_ACTIVATE_RETRY))
        (void)games_browser_replay_gate_chosen(
            &persistence,&game,&ui,&g,modal_result.binding,
            modal_result.action,modal_result.button);
      if (modal_result.resolution == APP_MODAL_CHOSEN &&
          modal_result.action == APP_MODAL_DELETE &&
          modal_result.button == 1 &&
          app_modal_binding_equal(modal_result.binding, current))
        (void)games_browser_delete_confirmed(&persistence, &game, &ui,
                                             &g, modal_result.binding);
      (void)games_browser_load_chosen(&persistence,&game,&ui,&g,&modal_result);
      games_browser_load_activation_dispatch(&persistence,&game,&ui,&g,&modal_result);
      restart_dispatch(&persistence,&game,&ui,&g,&modal_result);
      new_game_dispatch(&persistence,&game,&ui,&g,&modal_result);
      home_daily_dispatch(&persistence,&game,&ui,&g,&modal_result);
      home_daily_recover_confirmed(&persistence,&game,&ui,&g,&modal_result);
      home_daily_rollover_dispatch(&persistence,&game,&ui,&g,&modal_result);
      games_daily_activation_dispatch(&persistence,&game,&ui,&g,&modal_result);
      if (!running) break;
      g.dirty = true;
    }

    /* Drain lifecycle/reset events before accepting a native fallback choice. */
    renderer_recovery_sync(&g, &ui, false);
    renderer_recovery_dispatch(&persistence, &game, &ui, &g,
                               &running, &exit_status);
    if (!running) break;
    if (startup_loading_active) {
      if (app_suspended || !g.renderer_ready) {
        g.dirty=false;
        continue;
      }
      bool finished=persistence_startup_step(
          &persistence,startup_storage_continue,&g);
      bool context_ready=startup_storage_continue(&g);
      if (!finished || !context_ready) {
        if (context_ready && g.dirty)
          app_render_startup_splash(&g,ui.language);
        g.dirty=false;
        continue;
      }
      startup_loading_active=false;
      /* Publish writable state only after pending lifecycle/context has been
         handled, so default startup UI cannot rewrite loaded preferences. */
      persistence.enabled=persistence.lock_status==STORE_LOCK_ACQUIRED &&
                          persistence.profile_status==STORE_OK;
      audio_apply_preferences(&persistence);
      startup_apply_ready_preferences(&persistence,&ui,&g);
      startup_recovery_begin(&persistence,&ui,&g);
      g.dirty=true;
      if (startup_timings) {
        double ready_ms=wall_clock_ms();
        fprintf(stderr,
            "startup app_init_ms=%.1f profile_ms=%.1f ui_ready_ms=%.1f\n",
            initialized_at_ms-process_start_ms,
            ready_ms-profile_start_ms,ready_ms-process_start_ms);
      }
    }
    if (!startup_recovery_poll(&persistence,&ui,&g)) {
      exit_status=1;running=false;break;
    }
    if (startup_recovery.routing) {
      if (g.dirty && startup_storage_continue(&g))
        app_render_startup_splash(&g,ui.language);
      g.dirty=false;
      continue;
    }
#if defined(__ANDROID__)
    if (app_suspended) continue; /* No scans, rendering or audio. */
#endif
    renderer_recovery_sync(&g, &ui, false);
    if (!g.renderer_ready) {
      g.dirty = false; /* Suspended rendering must not hot-loop or scan. */
      continue;
    }
    ui_scroll_flush_preview();
    if(!ui_modal.active && journey_home_pump(&persistence,&ui))g.dirty=true;
    if (!ui_modal.active && ui.screen == APP_SCREEN_GAMES &&
        games_browser_scan_pump(&persistence, &g)) g.dirty = true;
    if (!ui_modal.active && home_daily_scan.active) {
      home_daily_scan_pump(&persistence,&game,&ui,&g);
      g.dirty=true;
    }
    if(settle_terminal(&persistence,&game,&ui))g.dirty=true;
    uint64_t checkpoint_now = now_ms();
    if (!ui_modal.active && ui.session_open && ui.result == RES_NONE &&
        ui.pause_reasons == 0 &&
        checkpoint_now - persistence.last_periodic_checkpoint_ms >=
            SUDOKURA_AUTOSAVE_MAX_MS) {
      (void)checkpoint_current_session(&persistence, &game, &ui);
      g.dirty=true;
    } else if (!ui_modal.active &&
               save_policy_checkpoint_due(&persistence.save_policy,
                                          checkpoint_now)) {
      (void)persistence_flush(&persistence);
      g.dirty=true;
    }
    if (ui_modal.active && ui.screen != ui_modal.request.binding.screen)
      ui_modal_invalidate();
    (void)app_settle_mobile_surface(&g,&ui);
    if(desktop_dynamic_frame_due(&ui))g.dirty=true;
    if(ui_feedback_finish(&ui))g.dirty=true;
    if(g.dirty)app_frame(&g,&game,&ui);
    else app_tick(&g,&game,&ui);
    ui_a11y_refresh(&persistence,&game,&ui,&g);
  }

  home_daily_cancel();
  renderer_recovery_sync(NULL, &ui, true);
  game_library_scan_close(&games_browser.scanner);
  free(games_browser.rows);
  app_shutdown(&g);
  return exit_status;
}
