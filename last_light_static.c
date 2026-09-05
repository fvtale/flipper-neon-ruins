/* Last Light Static — civic noir stealth slice for Flipper Zero.
 *
 * Controls
 *   D-pad  move between spaces
 *   OK     act where you are, or advance dialogue
 *   Back   leave, or refuse an offer
 *
 * The mission clock runs in real time. Risky actions cost extra minutes and
 * raise suspicion; suspicion at maximum ends the run. Which ending you reach
 * depends on what you carry, what you exposed, and who you left standing.
 */

#include <furi.h>
#include <gui/gui.h>
#include <input/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- model */

typedef enum {
    Room_Safehouse,
    Room_Alley,
    Room_CourtSquare,
    Room_CoffeeShop,
    Room_ServiceArcade,
    Room_CourthouseSteps,
    Room_RecordsLobby,
    Room_SecurityAnnex,
    Room_EvidenceCorridor,
    Room_TunnelWest,
    Room_TunnelEast,
    Room_UtilityJunction,
    Room_CityHallExterior,
    Room_CityHallSteps,
    Room_CityHallLobby,
    Room_CouncilGallery,
    Room_DataArchive,
    Room_SecurityWing,
    Room_Escape,
    Room_Rooftop,
    Room_COUNT,
} LlsRoomId;

typedef enum {
    Outcome_None,
    Outcome_Best,
    Outcome_Compromised,
    Outcome_FailedExpose,
    Outcome_Timeout,
    Outcome_Sellout,
    Outcome_Sacrifice,
    Outcome_EarlyDeath,
} LlsOutcome;

typedef struct {
    bool cloned_rfid;
    bool deck_module;
    bool evidence_drive;
    bool crosslink_module;
    bool speaker_planted;
    bool speaker_timed_correctly;
    bool spared_guard;
    bool executed_guard;
    bool killed_witness;
    bool hostage_attempted;
    bool eric_betrayed;
    bool accepted_sellout;
    bool crosslink_revealed;
    bool evidence_delivered;
    bool media_distortion;
    bool sacrifice_made;
} LlsFlags;

typedef struct {
    uint16_t total_seconds;
    uint16_t next_banner_threshold;
    bool show_banner;
    uint16_t banner_ticks;
} LlsClock;

typedef struct {
    LlsRoomId room;
    LlsOutcome outcome;
    LlsFlags flags;
    LlsClock clock;
    uint8_t suspicion;   /* 0..SUSPICION_MAX; maxing out ends the run */
    uint8_t pressure;    /* narrative heat, surfaced to the player */
    uint8_t health;
    uint8_t dialogue_node;
    bool in_dialogue;
    bool carrying_item;
    bool running;
    bool ended;          /* an ending is on screen; OK closes it */
    char banner[32];
    char message[192];
    FuriMutex* mutex;
} LlsGameState;

#define SUSPICION_MAX 6
#define MISSION_SECONDS 1800

/* ------------------------------------------------------------------ map
 * Left/Right walk the main route; Up/Down reach the rooms off it. -1 is a
 * wall. A plain table so the map stays readable and easy to extend. */

typedef struct {
    const char* name;
    const char* look;
    int8_t up, down, left, right;
} LlsRoom;

static const LlsRoom ROOMS[Room_COUNT] = {
    {"Safehouse", "Cold radiator. Dylan's map on the wall.",
     -1, -1, -1, Room_Alley},
    {"Service Alley", "Wet brick. A camera you know the arc of.",
     -1, -1, Room_Safehouse, Room_CourtSquare},
    {"Court Square", "Queues, pigeons, a permit table.",
     Room_CoffeeShop, Room_ServiceArcade, Room_Alley, Room_CourthouseSteps},
    {"Coffee Shop", "Ash has the window seat. Two cups.",
     -1, Room_CourtSquare, -1, -1},
    {"Service Arcade", "Staff doors. Badges on lanyards.",
     Room_CourtSquare, -1, -1, -1},
    {"Courthouse Steps", "Metal detector. A bored deputy.",
     -1, -1, Room_CourtSquare, Room_RecordsLobby},
    {"Records Lobby", "Numbered tickets. Nobody looks up.",
     Room_SecurityAnnex, -1, Room_CourthouseSteps, Room_EvidenceCorridor},
    {"Security Annex", "Nine feeds on one tired monitor.",
     -1, Room_RecordsLobby, -1, -1},
    {"Evidence Corridor", "Shelved boxes. One newer than the rest.",
     -1, -1, Room_RecordsLobby, Room_TunnelWest},
    {"Tunnel West", "Service tunnel. Water somewhere ahead.",
     Room_TunnelEast, -1, Room_EvidenceCorridor, Room_UtilityJunction},
    {"Tunnel East", "A dead branch. Old cable spools.",
     -1, Room_TunnelWest, -1, -1},
    {"Utility Junction", "The square's speakers wire through here.",
     -1, -1, Room_TunnelWest, Room_CityHallExterior},
    {"City Hall Exterior", "Floodlights. Two staffers smoking.",
     -1, -1, Room_UtilityJunction, Room_CityHallSteps},
    {"City Hall Steps", "Badge readers on both doors.",
     -1, -1, Room_CityHallExterior, Room_CityHallLobby},
    {"City Hall Lobby", "Marble. A directory. Eric is waiting.",
     -1, -1, Room_CityHallSteps, Room_CouncilGallery},
    {"Council Gallery", "Empty seats above an empty chamber.",
     -1, -1, Room_CityHallLobby, Room_DataArchive},
    {"Data Archive", "Racks, and a cabinet with a newer lock.",
     Room_SecurityWing, -1, Room_CouncilGallery, Room_Escape},
    {"Security Wing", "One guard, one desk, one door.",
     -1, Room_DataArchive, -1, -1},
    {"Loading Dock", "A van idling. Dylan on the phone.",
     Room_Rooftop, -1, Room_DataArchive, -1},
    {"Rooftop", "The whole grid, humming. A long drop.",
     -1, Room_Escape, -1, -1},
};

/* ------------------------------------------------------------- messaging */

static void lls_say(LlsGameState* g, const char* text) {
    strncpy(g->message, text, sizeof(g->message) - 1);
    g->message[sizeof(g->message) - 1] = '\0';
}

static void lls_banner(LlsGameState* g, const char* text) {
    strncpy(g->banner, text, sizeof(g->banner) - 1);
    g->banner[sizeof(g->banner) - 1] = '\0';
    g->clock.show_banner = true;
    g->clock.banner_ticks = 3;
}

/* Risky actions cost time and attention. */
static void lls_heat(LlsGameState* g, uint8_t suspicion, uint16_t seconds) {
    if(g->suspicion + suspicion >= SUSPICION_MAX) {
        g->suspicion = SUSPICION_MAX;
    } else {
        g->suspicion = (uint8_t)(g->suspicion + suspicion);
    }
    g->clock.total_seconds =
        (g->clock.total_seconds > seconds) ? (uint16_t)(g->clock.total_seconds - seconds) : 0;
}

static void lls_init(LlsGameState* g) {
    memset(g, 0, sizeof(*g));
    g->room = Room_Safehouse;
    g->outcome = Outcome_None;
    g->health = 5;
    g->pressure = 1;
    g->running = true;
    g->clock.total_seconds = MISSION_SECONDS;
    g->clock.next_banner_threshold = MISSION_SECONDS - 120;
    lls_banner(g, "WINDOW OPEN");
    lls_say(g, "Dylan: the module moves at the top of the hour. Get the drive, get out.");
}

/* ------------------------------------------------------------ the clock */

static void lls_tick(LlsGameState* g) {
    if(g->ended) return;

    if(g->clock.total_seconds > 0) g->clock.total_seconds--;

    if(g->clock.banner_ticks > 0) {
        g->clock.banner_ticks--;
        if(g->clock.banner_ticks == 0) g->clock.show_banner = false;
    }

    /* A time flash every two minutes, as the brief promises. */
    if(g->clock.total_seconds <= g->clock.next_banner_threshold && g->clock.total_seconds > 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%02u:%02u LEFT",
                 g->clock.total_seconds / 60, g->clock.total_seconds % 60);
        lls_banner(g, buf);
        g->clock.next_banner_threshold =
            (g->clock.total_seconds > 120) ? (uint16_t)(g->clock.total_seconds - 120) : 0;
    }
}

/* ---------------------------------------------------------------- endings */

static const char* lls_outcome_title(LlsOutcome o) {
    switch(o) {
    case Outcome_Best:         return "IT HOLDS";
    case Outcome_Compromised:  return "PICKED UP";
    case Outcome_FailedExpose: return "BURIED";
    case Outcome_Timeout:      return "TOO LATE";
    case Outcome_Sellout:      return "PAID";
    case Outcome_Sacrifice:    return "STATIC";
    case Outcome_EarlyDeath:   return "STOPPED";
    default:                   return "";
    }
}

static const char* lls_outcome_body(LlsOutcome o) {
    switch(o) {
    case Outcome_Best:
        return "Drive and module land together. Boring, procedural, and it sticks.";
    case Outcome_Compromised:
        return "Two staffers and a deputy. No shouting. Somebody knew your face already.";
    case Outcome_FailedExpose:
        return "The files run. Without clean provenance it reads as a filing error.";
    case Outcome_Timeout:
        return "The hour turns. The module leaves in a courier bag and nobody stops it.";
    case Outcome_Sellout:
        return "The number was real. So was the paperwork you signed after.";
    case Outcome_Sacrifice:
        return "You hold the door. Ash gets the drive out. The grid keeps humming.";
    case Outcome_EarlyDeath:
        return "It was never a fight you could win in a corridor.";
    default:
        return "";
    }
}

static void lls_end(LlsGameState* g, LlsOutcome o) {
    g->outcome = o;
    g->ended = true;
    lls_banner(g, lls_outcome_title(o));
    lls_say(g, lls_outcome_body(o));
}

static void lls_evaluate(LlsGameState* g) {
    if(g->ended) return;
    if(g->health == 0) { lls_end(g, Outcome_EarlyDeath); return; }
    if(g->suspicion >= SUSPICION_MAX) { lls_end(g, Outcome_Compromised); return; }
    if(g->clock.total_seconds == 0) { lls_end(g, Outcome_Timeout); return; }
}

/* Handing the drive over at the dock resolves the run. */
static void lls_deliver(LlsGameState* g) {
    LlsFlags* f = &g->flags;
    f->evidence_delivered = true;

    if(f->accepted_sellout) {
        lls_end(g, Outcome_Sellout);
    } else if(f->crosslink_revealed && !f->killed_witness) {
        lls_end(g, Outcome_Best);
    } else {
        /* Either no module to prove it, or a body between you and the story. */
        if(f->killed_witness) f->media_distortion = true;
        lls_end(g, Outcome_FailedExpose);
    }
}

/* -------------------------------------------------------------- interact */

static void lls_interact(LlsGameState* g) {
    LlsFlags* f = &g->flags;

    switch(g->room) {
    case Room_Safehouse:
        if(!f->deck_module) {
            f->deck_module = true;
            g->carrying_item = true;
            lls_say(g, "You pocket the deck. Dylan: don't clone anything you don't have to.");
        } else {
            lls_say(g, "Nothing else here worth carrying.");
        }
        break;

    case Room_Alley:
        lls_say(g, "The camera sweeps left for nine seconds. You count it twice and move on.");
        break;

    case Room_CourtSquare:
        if(f->speaker_planted && !f->speaker_timed_correctly) {
            f->speaker_timed_correctly = true;
            g->pressure++;
            if(g->suspicion > 0) g->suspicion--;
            lls_say(g, "Brick's crowd turns to the speakers. Every badge in the square follows.");
        } else {
            lls_say(g, "Permit queue, pigeons, a man selling phone cases. Nobody is looking yet.");
        }
        break;

    case Room_CoffeeShop:
        if(!g->in_dialogue) {
            g->in_dialogue = true;
            g->dialogue_node = 0;
            lls_say(g, "Ash: records is a decoy. The module is in the archive cabinet. OK.");
        }
        break;

    case Room_ServiceArcade:
        if(!f->deck_module) {
            lls_say(g, "Badges everywhere and nothing to read them with.");
        } else if(!f->cloned_rfid) {
            f->cloned_rfid = true;
            lls_heat(g, 1, 45);
            lls_say(g, "You stand close enough for one read. The deck buzzes once in your pocket.");
        } else {
            lls_say(g, "You have what you came for. Lingering is how people get remembered.");
        }
        break;

    case Room_CourthouseSteps:
        if(f->cloned_rfid) {
            lls_say(g, "The badge reads. The deputy doesn't look up from his phone.");
        } else {
            lls_heat(g, 2, 60);
            lls_say(g, "No badge. You turn around before he decides to care. He noticed anyway.");
        }
        break;

    case Room_RecordsLobby:
        lls_say(g, "Ticket 214. The clerk is three hours behind. Ash was right, it's a decoy.");
        break;

    case Room_SecurityAnnex:
        if(f->speaker_timed_correctly) {
            if(g->suspicion > 0) g->suspicion--;
            lls_say(g, "Nine feeds, one operator, and a protest pulling him to the window.");
        } else {
            lls_heat(g, 2, 30);
            lls_say(g, "You loop feed four with him right there. It works. He half-noticed.");
        }
        break;

    case Room_EvidenceCorridor:
        if(!f->cloned_rfid) {
            lls_say(g, "The corridor door wants a badge you don't have.");
        } else if(!f->evidence_drive) {
            f->evidence_drive = true;
            g->carrying_item = true;
            lls_heat(g, 1, 30);
            lls_say(g, "The newer box holds a drive with no case number. You reshelve the lid.");
        } else {
            lls_say(g, "You already have the drive. Don't get greedy.");
        }
        break;

    case Room_TunnelWest:
        lls_say(g, "Cold air from the junction. Nobody comes down here during permit hours.");
        break;

    case Room_TunnelEast:
        if(g->suspicion > 0) {
            g->suspicion--;
            lls_say(g, "You wait in the dead branch until your name stops being interesting.");
        } else {
            lls_say(g, "Spools, dust, and a rat that has seen worse than you.");
        }
        break;

    case Room_UtilityJunction:
        if(!f->speaker_planted) {
            f->speaker_planted = true;
            lls_heat(g, 1, 45);
            lls_say(g, "You bridge the square's speaker line. Brick gets his cue when you want it.");
        } else {
            lls_say(g, "The bridge is in. It only works once, so spend it well.");
        }
        break;

    case Room_CityHallExterior:
        lls_say(g, "Two staffers, one cigarette between them, talking about overtime.");
        break;

    case Room_CityHallSteps:
        if(f->cloned_rfid) {
            lls_say(g, "Second reader, same badge. City systems talk less than they claim.");
        } else {
            lls_heat(g, 2, 60);
            lls_say(g, "You try the door twice. The second try is the one somebody logs.");
        }
        break;

    case Room_CityHallLobby:
        if(!f->eric_betrayed) {
            f->eric_betrayed = true;
            g->pressure++;
            g->in_dialogue = true;
            g->dialogue_node = 10;
            lls_say(g, "Eric: they offered me a number. He isn't apologising. OK take, Back refuse.");
        } else {
            lls_say(g, "Eric is gone. The directory says the archive is on this floor.");
        }
        break;

    case Room_CouncilGallery:
        lls_say(g, "From up here the chamber is just chairs. The vote was last Tuesday.");
        break;

    case Room_DataArchive:
        if(!f->evidence_drive) {
            lls_say(g, "The cabinet is here, but with no drive there is nothing to tie it to.");
        } else if(!f->crosslink_module) {
            f->crosslink_module = true;
            f->crosslink_revealed = true;
            lls_heat(g, 1, 30);
            lls_say(g, "Crosslink module, serial intact. This is what makes the drive mean something.");
        } else {
            lls_say(g, "You have both halves. The dock is east.");
        }
        break;

    case Room_SecurityWing:
        if(f->spared_guard || f->executed_guard) {
            lls_say(g, "The desk is empty now. Whatever you chose, it's behind you.");
        } else if(!g->in_dialogue) {
            g->in_dialogue = true;
            g->dialogue_node = 20;
            lls_say(g, "The guard stands and reaches. Up to talk him down, Down to put him down.");
        }
        break;

    case Room_Escape:
        if(f->evidence_drive) {
            lls_deliver(g);
        } else {
            lls_say(g, "Dylan: without the drive there is nothing to hand anyone. Go back.");
        }
        break;

    case Room_Rooftop:
        if(f->evidence_drive && !f->sacrifice_made) {
            f->sacrifice_made = true;
            lls_end(g, Outcome_Sacrifice);
        } else {
            lls_say(g, "Wind, and the grid humming under it. Nothing up here but the drop.");
        }
        break;

    default:
        lls_say(g, "Nothing here.");
        break;
    }
}

/* Dialogue is a small state machine; nodes are grouped by scene. */
static void lls_dialogue(LlsGameState* g, InputKey key) {
    LlsFlags* f = &g->flags;

    /* Ash, coffee shop */
    if(g->dialogue_node < 10) {
        if(g->dialogue_node == 0) {
            g->dialogue_node = 1;
            lls_say(g, "Ash: arcade staff badge in through the side. Get close, don't linger.");
        } else {
            g->in_dialogue = false;
            g->dialogue_node = 0;
            lls_say(g, "Ash leaves first. You finish the coffee so the table looks normal.");
        }
        return;
    }

    /* Eric, lobby. OK accepts the offer, Back refuses it. */
    if(g->dialogue_node < 20) {
        g->in_dialogue = false;
        if(key == InputKeyBack) {
            lls_say(g, "You tell him no. He looks relieved, which is somehow worse.");
        } else {
            f->accepted_sellout = true;
            lls_say(g, "You take the number. It clears before you reach the archive.");
        }
        return;
    }

    /* Guard, security wing. Up spares, Down kills, anything else costs you. */
    if(key == InputKeyUp) {
        f->spared_guard = true;
        g->in_dialogue = false;
        lls_heat(g, 1, 30);
        lls_say(g, "You talk. He sits back down and decides he saw nobody. Costs you a minute.");
    } else if(key == InputKeyDown) {
        f->executed_guard = true;
        f->killed_witness = true;
        g->in_dialogue = false;
        g->pressure++;
        lls_say(g, "Fast and loud, and now there is a body in a corridor with cameras.");
    } else {
        if(g->health > 0) g->health--;
        lls_say(g, "He gets a hand on you first. Up to talk, Down to fight.");
    }
}

/* ------------------------------------------------------------------ draw */

/* Wrap into 21-character lines, breaking on spaces. */
static void lls_draw_wrapped(Canvas* canvas, const char* text, int x, int y, int max_lines) {
    char line[24];
    int len = (int)strlen(text);
    int start = 0, drawn = 0;

    while(start < len && drawn < max_lines) {
        int take = len - start;
        if(take > 21) {
            take = 21;
            int brk = take;
            while(brk > 0 && text[start + brk] != ' ') brk--;
            if(brk > 8) take = brk;
        }
        memcpy(line, text + start, (size_t)take);
        line[take] = '\0';
        canvas_draw_str(canvas, x, y + drawn * 9, line);
        start += take;
        while(start < len && text[start] == ' ') start++;
        drawn++;
    }
}

static void lls_draw(Canvas* canvas, void* ctx) {
    LlsGameState* g = ctx;
    char status[32];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, g->clock.show_banner ? g->banner : ROOMS[g->room].name);
    canvas_draw_line(canvas, 0, 12, 127, 12);

    canvas_set_font(canvas, FontSecondary);

    if(g->ended) {
        lls_draw_wrapped(canvas, g->message, 2, 24, 4);
        canvas_draw_str(canvas, 2, 62, "OK to close");
        return;
    }

    lls_draw_wrapped(canvas, g->message, 2, 23, 3);

    /* The room's own line sits under the message when there is space. */
    if(strlen(g->message) < 64) {
        canvas_draw_str(canvas, 2, 50, ROOMS[g->room].look);
    }

    canvas_draw_line(canvas, 0, 53, 127, 53);
    snprintf(status, sizeof(status), "T%02u:%02u S%u HP%u %s",
             g->clock.total_seconds / 60,
             g->clock.total_seconds % 60,
             g->suspicion,
             g->health,
             g->flags.evidence_drive ? (g->flags.crosslink_module ? "D+M" : "D") : "-");
    canvas_draw_str(canvas, 2, 62, status);
}

/* ----------------------------------------------------------------- input */

static void lls_move(LlsGameState* g, int8_t target) {
    if(target < 0) {
        lls_say(g, "No way through there.");
        return;
    }
    g->room = (LlsRoomId)target;
    lls_say(g, ROOMS[g->room].look);
}

static void lls_input(InputEvent* e, void* ctx) {
    LlsGameState* g = ctx;
    if(e->type != InputTypeShort) return;

    furi_mutex_acquire(g->mutex, FuriWaitForever);

    if(g->ended) {
        if(e->key == InputKeyOk || e->key == InputKeyBack) g->running = false;
        furi_mutex_release(g->mutex);
        return;
    }

    if(g->in_dialogue) {
        lls_dialogue(g, e->key);
        lls_evaluate(g);
        furi_mutex_release(g->mutex);
        return;
    }

    switch(e->key) {
    case InputKeyUp:    lls_move(g, ROOMS[g->room].up); break;
    case InputKeyDown:  lls_move(g, ROOMS[g->room].down); break;
    case InputKeyLeft:  lls_move(g, ROOMS[g->room].left); break;
    case InputKeyRight: lls_move(g, ROOMS[g->room].right); break;
    case InputKeyOk:    lls_interact(g); break;
    case InputKeyBack:  g->running = false; break;
    default: break;
    }

    lls_evaluate(g);
    furi_mutex_release(g->mutex);
}

/* ------------------------------------------------------------------ main */

int32_t last_light_static_app(void* p) {
    UNUSED(p);

    LlsGameState* g = malloc(sizeof(LlsGameState));
    if(!g) return 255;
    lls_init(g);

    g->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!g->mutex) {
        free(g);
        return 255;
    }

    ViewPort* view_port = view_port_alloc();
    view_port_draw_callback_set(view_port, lls_draw, g);
    view_port_input_callback_set(view_port, lls_input, g);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, view_port, GuiLayerFullscreen);

    while(g->running) {
        furi_mutex_acquire(g->mutex, FuriWaitForever);
        lls_tick(g);
        lls_evaluate(g);
        furi_mutex_release(g->mutex);

        view_port_update(view_port);
        furi_delay_ms(1000);
    }

    gui_remove_view_port(gui, view_port);
    view_port_free(view_port);
    furi_record_close(RECORD_GUI);
    furi_mutex_free(g->mutex);
    free(g);
    return 0;
}
