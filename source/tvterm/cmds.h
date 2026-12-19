#ifndef TVTERM_CMDS_H
#define TVTERM_CMDS_H

#include <tvision/tv.h>

enum : ushort
{
    cmGrabInput = 100,
    cmReleaseInput,
    cmTileCols,
    cmTileRows,
    cmStartSelection,
    cmDetach,         // Only under dtach.
    // Commands that cannot be deactivated.
    cmNewTerm = 2000,
    cmCheckTerminalUpdates,
    cmTerminalUpdated,
    cmGetOpenTerms,
    cmCopySelection,
    cmCancelSelection,
    cmNewClaude,
    cmNewAntigravity,
    cmNewShell,
    cmSessionList,
    cmNextWaiting,
    cmAbout,
    cmResumeMore,
    cmRenameSession,
    cmExitOptions,
    cmAttachFile,
    cmWebTerminal,
    cmResume0 = 2100, // ... cmResume0 + 8: File > Resume entries.
    cmWsNew = 2200,
    cmWsRename,
    cmWsClose,
    cmWsNext,
    cmWsPrev,
    cmWs0 = 2210,     // ... cmWs0 + 8: Workspace > entries.
    cmClaude0 = 2300, // ... Claude slash commands (see claudeCommands in app.cc).
    cmAgy0 = 2350,    // ... Antigravity slash commands (see agyCommands in app.cc).
    cmTheme0 = 2400,  // ... Options > Theme entries (see themes in theme.cc).
    cmSwitchSession0 = 2500, // ... cmSwitchSession0 + 29: Sessions menu entries.
};

enum : ushort
{
    hcMenu = 1000,
    hcInputGrabbed,
    hcSelecting,
};

#endif // TVTERM_CMDS_H
