#pragma once

#include "IconsFontAwesome6.h"
#include "imshell/icons.hpp"
#include <string>

// the platform's own icon by role, Font Awesome where it has none; each is a glyph valid for the process
namespace icon {
    inline const char* server() { return imshell::Icon("server.rack", ICON_FA_SERVER); }
    inline const char* check() { return imshell::Icon("checkmark", ICON_FA_CHECK); }
    inline const char* xmark() { return imshell::Icon("xmark", ICON_FA_XMARK); }
    inline const char* chevron_right() { return imshell::Icon("chevron.right", ICON_FA_CHEVRON_RIGHT); }
    inline const char* folder_plus() { return imshell::Icon("folder.badge.plus", ICON_FA_FOLDER_PLUS); }
    inline const char* folder() { return imshell::Icon("folder", ICON_FA_FOLDER); }
    inline const char* copy() { return imshell::Icon("doc.on.doc", ICON_FA_COPY); }
    inline const char* chevron_down() { return imshell::Icon("chevron.down", ICON_FA_CHEVRON_DOWN); }
    inline const char* paperclip() { return imshell::Icon("paperclip", ICON_FA_PAPERCLIP); }
    inline const char* magnifying_glass() { return imshell::Icon("magnifyingglass", ICON_FA_MAGNIFYING_GLASS); }
    inline const char* laptop() { return imshell::Icon("laptopcomputer", ICON_FA_LAPTOP); }
    inline const char* arrow_up() { return imshell::Icon("arrow.up", ICON_FA_ARROW_UP); }
    inline const char* arrow_left() { return imshell::Icon("arrow.left", ICON_FA_ARROW_LEFT); }
    inline const char* triangle_exclamation() { return imshell::Icon("exclamationmark.triangle", ICON_FA_TRIANGLE_EXCLAMATION); }
    inline const char* thumbtack() { return imshell::Icon("pin", ICON_FA_THUMBTACK); }
    inline const char* layer_group() { return imshell::Icon("square.3.layers.3d", ICON_FA_LAYER_GROUP); }
    inline const char* file() { return imshell::Icon("doc", ICON_FA_FILE); }
    inline const char* code_fork() { return imshell::Icon("arrow.triangle.branch", ICON_FA_CODE_FORK); }
    inline const char* trash() { return imshell::Icon("trash", ICON_FA_TRASH); }
    inline const char* terminal() { return imshell::Icon("terminal", ICON_FA_TERMINAL); }
    inline const char* rotate_left() { return imshell::Icon("arrow.counterclockwise", ICON_FA_ROTATE_LEFT); }
    inline const char* rotate() { return imshell::Icon("arrow.clockwise", ICON_FA_ROTATE); }
    inline const char* robot() { return imshell::Icon("cpu", ICON_FA_ROBOT); }
    inline const char* pen_to_square() { return imshell::Icon("square.and.pencil", ICON_FA_PEN_TO_SQUARE); }
    inline const char* key() { return imshell::Icon("key", ICON_FA_KEY); }
    inline const char* gear() { return imshell::Icon("gearshape", ICON_FA_GEAR); }
    inline const char* folder_open() { return imshell::Icon("folder", ICON_FA_FOLDER_OPEN); }
    inline const char* code_branch() { return imshell::Icon("arrow.triangle.branch", ICON_FA_CODE_BRANCH); }
    inline const char* turn_up() { return imshell::Icon("arrow.turn.up.left", ICON_FA_TURN_UP); }
    inline const char* tower_broadcast() { return imshell::Icon("antenna.radiowaves.left.and.right", ICON_FA_TOWER_BROADCAST); }
    inline const char* stop() { return imshell::Icon("stop.fill", ICON_FA_STOP); }
    inline const char* shield_halved() { return imshell::Icon("shield.lefthalf.filled", ICON_FA_SHIELD_HALVED); }
    inline const char* plus() { return imshell::Icon("plus", ICON_FA_PLUS); }
    inline const char* palette() { return imshell::Icon("paintpalette", ICON_FA_PALETTE); }
    inline const char* mobile_screen() { return imshell::Icon("iphone", ICON_FA_MOBILE_SCREEN); }
    inline const char* list() { return imshell::Icon("list.bullet", ICON_FA_LIST); }
    inline const char* link() { return imshell::Icon("link", ICON_FA_LINK); }
    inline const char* keyboard() { return imshell::Icon("keyboard", ICON_FA_KEYBOARD); }
    inline const char* folder_tree() { return imshell::Icon("list.bullet.indent", ICON_FA_FOLDER_TREE); }
    inline const char* code_pull_request() { return imshell::Icon("arrow.triangle.pull", ICON_FA_CODE_PULL_REQUEST); }
    inline const char* code_compare() { return imshell::Icon("arrow.left.arrow.right", ICON_FA_CODE_COMPARE); }
    inline const char* circle_info() { return imshell::Icon("info.circle", ICON_FA_CIRCLE_INFO); }
    inline const char* circle_half_stroke() { return imshell::Icon("circle.lefthalf.filled", ICON_FA_CIRCLE_HALF_STROKE); }
    inline const char* circle_check() { return imshell::Icon("checkmark.circle", ICON_FA_CIRCLE_CHECK); }
    inline const char* circle() { return imshell::Icon("circle.fill", ICON_FA_CIRCLE); }
    inline const char* bell() { return imshell::Icon("bell", ICON_FA_BELL); }
    inline const char* bars_staggered() { return imshell::Icon("line.3.horizontal", ICON_FA_BARS_STAGGERED); }
    inline const char* arrow_up_right_from_square() { return imshell::Icon("arrow.up.right.square", ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE); }
    inline const char* arrow_right() { return imshell::Icon("arrow.right", ICON_FA_ARROW_RIGHT); }
    inline const char* arrow_down() { return imshell::Icon("arrow.down", ICON_FA_ARROW_DOWN); }
    inline const char* align_left() { return imshell::Icon("text.alignleft", ICON_FA_ALIGN_LEFT); }
    inline const char* doc_text() { return imshell::Icon("doc.text", ICON_FA_FILE_LINES); }
    inline const char* pencil() { return imshell::Icon("pencil", ICON_FA_PEN); }
    inline const char* sparkles() { return imshell::Icon("sparkles", ICON_FA_WAND_SPARKLES); }
    inline const char* globe() { return imshell::Icon("globe", ICON_FA_GLOBE); }

    // a glyph and its text, as one label
    inline std::string label(const char* glyph, const std::string& text) { return std::string(glyph) + text; }
} // namespace icon
