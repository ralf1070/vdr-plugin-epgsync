/*
 * thread.h: thread doing the actual work
 *
 * See the README file for copyright information and how to reach the author.
 */

#ifndef _EPGSYNC_THREAD__H
#define _EPGSYNC_THREAD__H

#include <vdr/thread.h>
#include <vdr/tools.h>
#include <vdr/plugin.h>
#include "svdrpservice.h"
#include <time.h>

class cEpgSyncThread: public cThread {
	private:
		cPlugin *plugin;
		SvdrpConnection_v1_0 svdrp;
		cString serverName;
		bool connectionLost;
		time_t last;
		int removedEvents;
	protected:
		virtual void Action();
		bool Connect();
		void Disconnect();
		void Execute(SvdrpCommand_v1_0 &Cmd, const char *Command);
		bool CmdLSTE(FILE *f, const char *Arg = NULL);
		// Imports the EPG data in f. If Replace is true, f holds the
		// complete schedules of its channels, and events that are no
		// longer in them are removed.
		void AddSchedule(FILE *f, bool Replace = true);
	public:
		time_t LastRun() const { return last; };
		cEpgSyncThread();
		virtual ~cEpgSyncThread();
};

#endif //_EPGSYNC_THREAD__H
