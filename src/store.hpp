#pragma once

#include <map>
#include <tuple>
#include "thread.hpp"
#include <filesystem>
#include <memory>
#include <vector>

// what survives a launch: the opened folders and the thread list. only what names a
// conversation is kept: the agent holds the transcript and replays it on session/load.
// shortcut: one json file; a table with row versions comes with the sync protocol
namespace Store {
    // a folder threads are started in; host empty = this machine
    struct Project {
        std::string host, cwd;
        bool operator==(const Project&) const = default;
    };
    struct Data {
        bool onboarded = false;
        std::vector<std::string> agents; // ids turned on: what the pickers offer
        std::string theme = "tokyo-night"; // an imshell theme id
        // the project each machine was last filtered to: its folder, "" = all projects (key: the host, "" = this computer)
        std::map<std::string, std::string> filters;
        std::string lastAgent; // the agent a new thread starts with (the last one picked or used)
        // what the system tells the user: a thread needs an answer, a turn finished, and whether it
        // also does so for a thread that is not the open one while the window is in front
        bool notifyAnswer = true, notifyFinished = true, notifyOthers = true;
        // closing the window hides it and the app keeps running from the tray (desktop, when a tray icon shows)
        bool keepRunning = true;
        // threads run in a core that outlives the window (docs/core.md); off: they run in the window and quit with it
        bool keepWorking = true;
        // panel sizes as the user dragged them: the list's width, the chat's share beside the
        // files, the file tree's width, the chat's share above the terminal
        // pixels; 0: not sized yet (the panels share the room)
        float sidebarWidth = 264, filesWidth = 0, treeWidth = 220, terminalHeight = 240;
        bool sidebarHidden = false; // the thread list is hidden (title-bar toggle)
        // the OS window as it was left (points): width, height, x, y; empty = not saved yet
        std::vector<int> window;
        std::string lastSession;         // the thread that was open: opened again at launch
        Project filter; // the project the sidebar lists; empty cwd: all of them
        // per agent, the model, mode, ... last picked: what its next new thread starts with
        std::map<std::string, std::map<std::string, std::string>> defaults;
        std::vector<std::string> machines; // ssh hosts added in Settings, besides those a project is on
        std::string machine; // the working machine: an ssh host, empty = this computer
        bool allMachines = true; // the tree shows every machine (the pill says so); off: only the working one. a phone always shows one
        // the sidebar tree: "m:<host>" and "p:<host>\n<folder>" of what is open ("m:" = this computer); "init" once seeded
        std::vector<std::string> expanded;
        std::vector<std::string> importAsked; // hosts whose earlier sessions were offered once
        // the files picked in the @ list, per "host\nfolder": path, times, and when last (what ranks first next time; 50 a folder)
        std::map<std::string, std::vector<std::tuple<std::string, int, long long>>> picks;
        std::vector<Project> projects;
        std::vector<std::unique_ptr<Thread>> threads;
    };

    // the data folder holds state.json (what the core owns: threads, projects, machines, agents, defaults)
    // and settings.json (this device: theme, window, panels, filters, notifications)
    Data load(const std::filesystem::path& dir);
    std::vector<int> loadWindow(const std::filesystem::path& dir); // just the saved window rect, for before the window exists
    void save(const std::filesystem::path& dir, const Data& data); // both files
    void saveState(const std::filesystem::path& dir, const Data& data);    // the core saves only this one
    void saveSettings(const std::filesystem::path& dir, const Data& data);
    // what a core owns besides its threads, as it crosses to a window: the lists and the remembered picks
    nlohmann::json stateJson(const Data& data);
} // namespace Store
