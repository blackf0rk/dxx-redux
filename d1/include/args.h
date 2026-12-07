/*
THE COMPUTER CODE CONTAINED HEREIN IS THE SOLE PROPERTY OF PARALLAX
SOFTWARE CORPORATION ("PARALLAX").  PARALLAX, IN DISTRIBUTING THE CODE TO
END-USERS, AND SUBJECT TO ALL OF THE TERMS AND CONDITIONS HEREIN, GRANTS A
ROYALTY-FREE, PERPETUAL LICENSE TO SUCH END-USERS FOR USE BY SUCH END-USERS
IN USING, DISPLAYING,  AND CREATING DERIVATIVE WORKS THEREOF, SO LONG AS
SUCH USE, DISPLAY OR CREATION IS FOR NON-COMMERCIAL, ROYALTY OR REVENUE
FREE PURPOSES.  IN NO EVENT SHALL THE END-USER USE THE COMPUTER CODE
CONTAINED HEREIN FOR REVENUE-BEARING PURPOSES.  THE END-USER UNDERSTANDS
AND AGREES TO THE TERMS HEREIN AND ACCEPTS THE SAME BY USE OF THIS FILE.
COPYRIGHT 1993-1998 PARALLAX SOFTWARE CORPORATION.  ALL RIGHTS RESERVED.
*/

/*
 *
 * Prototypes for accessing arguments.
 *
 */



#ifndef _ARGS_H
#define _ARGS_H

#include "pstypes.h"

extern int Num_args;
extern char *Args[];
extern void InitArgs(int argc, char **argv);
extern void args_exit();

// Struct that keeps all variables used by FindArg
//   Sys - System Options
//   Ctl - Control Options
//   Snd - Sound Options
//   Gfx - Graphics Options
//   Ogl - OpenGL Options
//   Mpl - Multiplayer Options
//   Edi - Editor Options
//   Dbg - Debugging/Undocumented Options
typedef struct Arg
{
	int SysShowCmdHelp;
	int SysUseNiceFPS;
	int SysMaxFPS;
	char *SysHogDir;
	int SysNoHogDir;
	const char *SysUserDir;
	int SysUsePlayersDir;
	int SysLowMem;
	char *SysPilot;
	int SysWindow;
	int SysNoBorders;
	int SysAutoDemo;
	int SysNoTitles;
	int CtlNoCursor;
	int CtlNoMouse;
	int CtlNoJoystick;
	int CtlNoStickyKeys;
	int SndNoSound;
	int SndNoMusic;
	int SndDisableSdlMixer;
	int GfxHiresFNTAvailable;
#ifdef OGL
	int OglFixedFont;
#endif
	int EdiNoBm;
	const char *MplUdpHostAddr;
	int MplUdpHostPort;
	int MplUdpMyPort;
	int MplNoDmdb;
	int MplWatch;
	const char *MplWatchHost;
	int MplWatchOnce;
	const char *MplJoin;
	int MplWatchControl;
	int MplWatchRecord;         // -watch_record: record each game watched (demos/, with every object and pilot)
	const char *MplWatchDemo;   // -watch_demo <file>: replay that recording (in demos/) as if watching it
	int MplAutopilot;
	int MplBot;                 // -bot [skill 1-5]: the ship flies itself as a computer opponent (bot.c); 0 when not
	const char *BotDump;        // -bot_dump <file>: with -watch_demo, write every frame of that recording to the file and quit
	int MplAutohost;
	const char *MplAutohostName; // -autohost_name <name>: the game's name in the games list (15 characters at most)
	int MplAutohostTrack;        // -autohost_track: list the game on the tracker, open to anyone (else it's off it)
	int MplAutohostPlayers;      // -autohost_players <n>: at most this many pilots (2: a duel); 0 for the saved setting
	int MplAutohostObservers;    // -autohost_observers <n>: room for this many watching; 0 for the default (2)
	int MplAutojoin;
	const char *MplAutomission;
	int MplWatchW, MplWatchH;
#ifdef USE_TRACKER
	const char *MplTrackerAddr;
	int MplTrackerPort;
#endif
	int DbgVerbose;
	int DbgSafelog;
	int DbgNoRun;
	int DbgRenderStats;
	char *DbgAltTex;
	char *DbgTexMap;
	int DbgShowMemInfo;
	int DbgUseDoubleBuffer;
	int DbgBigPig;
	int DbgBpp;
#ifdef OGL
	int DbgAltTexMerge;
	int DbgGlIntensity4Ok;
	int DbgGlLuminance4Alpha4Ok;
	int DbgGlRGBA2Ok;
	int DbgGlReadPixelsOk;
	int DbgGlGetTexLevelParamOk;
#else
	int DbgSdlHWSurface;
	int DbgSdlASyncBlit;
#endif
	int LogNetTraffic; 
	int GameLogTimeStamp;
	int GameLogSplit;
} __pack__ Arg;

extern struct Arg GameArg;

#endif
