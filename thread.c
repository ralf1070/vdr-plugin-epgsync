#include <vdr/plugin.h>
#include <vdr/epg.h>
#include <vdr/channels.h>
#include <vdr/skins.h>
#include <vdr/i18n.h>
#include <vdr/config.h>
#include <vdr/svdrp.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>
#include <string.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include "setup.h"
#include "thread.h"

#if APIVERSNUM >= 20301
// The events of each channel in EPG data, as pairs of event id and start
// time
typedef std::map<std::string, std::set<std::pair<tEventID, time_t> > > tImportedEvents;

static void GetImportedEvents(FILE *f, tImportedEvents &Events)
{
	std::set<std::pair<tEventID, time_t> > *channel = NULL;
	cReadLine readLine;
	char *s;
	while ((s = readLine.Read(f)) != NULL) {
		if (*s == 'C') {
			char *p = skipspace(s + 1);
			char *e = strchr(p, ' ');
			channel = &Events[std::string(p, e ? e - p : strlen(p))];
		}
		else if (*s == 'E' && channel) {
			unsigned int eventId;
			intmax_t startTime;
			if (sscanf(s + 1, "%u %jd", &eventId, &startTime) == 2)
				channel->insert(std::make_pair(tEventID(eventId), time_t(startTime)));
		}
	}
}

// VDR's cSchedules::Read() finds an existing event only by its start time
// and never removes one. So an event whose start time has changed on the
// remote VDR is added a second time, and one that was dropped there stays
// here. After a complete schedule has been read, this removes the events
// of its channel that are not in it (unless a timer uses them). Returns the
// number of removed events.
static int RemoveStaleEvents(const tImportedEvents &Events)
{
	int removed = 0;
	LOCK_SCHEDULES_WRITE;
	for (tImportedEvents::const_iterator it = Events.begin(); it != Events.end(); ++it) {
		cSchedule *schedule = (cSchedule *)Schedules->GetSchedule(tChannelID::FromString(it->first.c_str()));
		if (!schedule)
			continue;
		// cSchedules::Read() has updated the event it found by the start
		// time, but kept its event id, which the remote VDR may have
		// changed; that event is kept and gets the remote id
		std::set<const cEvent *> keep;
		for (std::set<std::pair<tEventID, time_t> >::const_iterator e = it->second.begin(); e != it->second.end(); ++e) {
			cEvent *event = (cEvent *)schedule->GetEventByTime(e->second);
			if (event) {
				event->SetEventID(e->first);
				keep.insert(event);
			}
		}
		int n = 0;
		const cEvent *next;
		for (const cEvent *event = schedule->Events()->First(); event; event = next) {
			next = schedule->Events()->Next(event);
			// events without a start time (NVOD) can't be found again
			if (event->StartTime() > 0 && !keep.count(event) && !event->HasTimer()) {
				schedule->DelEvent((cEvent *)event);
				n++;
			}
		}
		if (n) {
			schedule->SetModified();
			removed += n;
		}
	}
	return removed;
}
#endif

#define EPGSYNC_SLEEPMS 30
#define EPGSYNC_PEERTIMEOUT 120 // seconds to wait for VDR's own SVDRP connection
// cSchedules::Read() processes all channels and schedules on each call,
// so several channels are imported at once
#define EPGSYNC_BATCHSIZE 50

bool IsType(const cChannel* Channel, eChannelTypes Type)
{
	if (!Channel)
		return false;

	if (Type == ctAll)
		return true;

	cString source = cSource::ToString(Channel->Source());
	char c = ((const char*) source)[0];
	switch (c) {
		case 'C':
			// analogtv-, pvrinput-, pvrusb2-plugin
			if (Channel->Ca() >= 0xa0 && Channel->Ca() <= 0xa2)
				return Type == ctAnalog;
			else
				return Type == ctDVB_C;
		case 'I':
			return Type == ctIptv;
		case 'S':
			return Type == ctDVB_S;
		case 'T':
			return Type == ctDVB_T;
		case 'V':
			return Type == ctAnalog;
		default:
			return false;
	}
}

#if APIVERSNUM < 20301
cChannel *GetChannelByName(const char* Name, const cChannel *IgnoreChannel = NULL, eChannelTypes Type = ctAll)
#else
const cChannel *GetChannelByName(const char* Name, const cChannel *IgnoreChannel = NULL, eChannelTypes Type = ctAll)
#endif
{
#if APIVERSNUM < 20301
	for (cChannel *channel = Channels.First(); channel; channel = Channels.Next(channel)) {
#else
	LOCK_CHANNELS_READ;
	for (const cChannel *channel = Channels->First(); channel; channel = Channels->Next(channel)) {
#endif
		if (strcasecmp(Name, channel->Name()) == 0 || strcasecmp(Name, channel->ShortName()) == 0) {
			if (IsType(channel, Type) && channel != IgnoreChannel)
				return channel;
		}
	}
	return NULL;
}

void cEpgSyncThread::Action() {
	SetPriority(15);

	connectionLost = false;
	plugin = cPluginManager::GetPlugin("svdrpservice");
#if APIVERSNUM < 20301
	if (!plugin) {
		esyslog("EpgSync: Plugin svdrpservice not available");
		return;
	}
#endif

	if (!Connect()) {
		Skins.QueueMessage(mtError, tr("EpgSync: Unable to connect to Server"));
		return;
	}

	FILE *f = tmpfile();
	if (!f) {
		esyslog("EpgSync: Unable to open temporary file");
		Disconnect();
		return;
	}

	// Get now and next
	removedEvents = 0;
	if (EpgSyncSetup.nowNext && CmdLSTE(f, "now") && CmdLSTE(f, "next")) {
		// only two events of each channel
		AddSchedule(f, false);
	}

	// VDR's own SVDRP connection is locked while a command is executed,
	// so it is used channel by channel
	if (EpgSyncSetup.channelByChannel || !plugin) {
		// Get channel by channel
		int pending = 0;
		if (EpgSyncSetup.redirectChannels == rcmId) {
			// Direct import, no mapping:
			// loop through local channels, get channels by ID
#if APIVERSNUM < 20301
			cSchedulesLock *lock = NULL;
			for (cChannel *channel = Channels.First(); channel && Running();
					channel = Channels.Next(channel)) {
				if (!lock)
					lock = new cSchedulesLock();
				if (cSchedules::Schedules(*lock)->GetSchedule(channel)) {
					DELETENULL(lock);
					if (CmdLSTE(f, *channel->GetChannelID().ToString()) &&
							++pending >= EPGSYNC_BATCHSIZE) {
						AddSchedule(f);
						pending = 0;
					}
					cCondWait::SleepMs(EPGSYNC_SLEEPMS);
				}
			}
			DELETENULL(lock);
#else
			// AddSchedule() needs write locks on channels and schedules,
			// so the channels are collected before
			cStringList channelIds;
			{
				LOCK_CHANNELS_READ;
				LOCK_SCHEDULES_READ;
				for (const cChannel *channel = Channels->First(); channel;
						channel = Channels->Next(channel)) {
					if (Schedules->GetSchedule(channel))
						channelIds.Append(strdup(channel->GetChannelID().ToString()));
				}
			}
			for (int i = 0; i < channelIds.Size() && Running() && !connectionLost; i++) {
				if (CmdLSTE(f, channelIds[i]) && ++pending >= EPGSYNC_BATCHSIZE) {
					AddSchedule(f);
					pending = 0;
				}
				cCondWait::SleepMs(EPGSYNC_SLEEPMS);
			}
#endif
		}
		else {
			// Map channels by name:
			// loop through remote channel list, get channels by number
			SvdrpCommand_v1_0 cmd;
			Execute(cmd, "LSTC");

			if (cmd.responseCode == 250) {
				for (cLine *line = cmd.reply.First(); line && Running() && !connectionLost;
						line = cmd.reply.Next(line)) {
					const char* s = line->Text();
					const char* p = strchr(s, ' ');
					if (p && p > s) {
						if (CmdLSTE(f, cString::sprintf("%.*s", (int)(p - s), s)) &&
								++pending >= EPGSYNC_BATCHSIZE) {
							AddSchedule(f);
							pending = 0;
						}
						cCondWait::SleepMs(EPGSYNC_SLEEPMS);
					}
					else {
	        				esyslog("EpgSync: LSTC returned channel without number: %s", line->Text());
					}
				}
			}
			else {
				cLine *line = cmd.reply.First();
	        		esyslog("EpgSync: LSTC error %hu %s", cmd.responseCode,
					line ? line->Text() : "");
			}
		}
		if (pending > 0)
			AddSchedule(f);
	}
	else {
		// Get complete epg
		if (CmdLSTE(f))
			AddSchedule(f);
	}
	fclose(f);

	Disconnect();
	if (removedEvents)
		isyslog("EpgSync: removed %d events that are no longer in the remote EPG", removedEvents);
	cSchedules::Cleanup(true);
	// a sync that lost its connection doesn't count as done
	if (!connectionLost)
		last = time(NULL);
}

bool cEpgSyncThread::Connect() {
	if (plugin) {
		svdrp.handle = -1;
		for (int i = 0; svdrp.handle < 0 && i < EpgSyncSetup.connectAttempts && Running(); i++) {
			if (i > 0)
				cCondWait::SleepMs((1 << i) * 1000);
			svdrp.serverIp = EpgSyncSetup.serverIp;
			svdrp.serverPort = EpgSyncSetup.serverPort;
			svdrp.shared = EpgSyncSetup.channelByChannel;
			plugin->Service("SvdrpConnection-v1.0", &svdrp);
		}
		return svdrp.handle >= 0;
	}
#if APIVERSNUM >= 20301
	// Without svdrpservice the connection of VDR to its default host
	// (or to its only peer) is used. It is there only once the VDRs
	// have discovered each other, which may take a while after startup.
	for (int i = 0; i < EPGSYNC_PEERTIMEOUT && Running(); i++) {
		cStringList serverNames;
		if (GetSVDRPServerNames(&serverNames)) {
			if (*Setup.SVDRPDefaultHost) {
				if (serverNames.Find(Setup.SVDRPDefaultHost) >= 0) {
					serverName = Setup.SVDRPDefaultHost;
					return true;
				}
			}
			else if (serverNames.Size() == 1) {
				serverName = serverNames[0];
				return true;
			}
		}
		cCondWait::SleepMs(1000);
	}
	esyslog("EpgSync: No SVDRP connection to %s", *Setup.SVDRPDefaultHost ? Setup.SVDRPDefaultHost : "a single remote VDR");
#endif
	return false;
}

void cEpgSyncThread::Disconnect() {
	if (plugin)
		plugin->Service("SvdrpConnection-v1.0", &svdrp);
}

void cEpgSyncThread::Execute(SvdrpCommand_v1_0 &Cmd, const char *Command) {
	if (plugin) {
		Cmd.command = cString::sprintf("%s\r\n", Command);
		Cmd.handle = svdrp.handle;
		plugin->Service("SvdrpCommand-v1.0", &Cmd);
		return;
	}
	Cmd.reply.Clear();
	Cmd.responseCode = 0;
#if APIVERSNUM >= 20301
	cStringList response;
	if (ExecSVDRPCommand(serverName, Command, &response)) {
		for (int i = 0; i < response.Size(); i++) {
			const char *value = SVDRPValue(response[i]);
			Cmd.reply.Add(new cLine(value ? value : ""));
		}
		if (response.Size() > 0)
			Cmd.responseCode = SVDRPCode(response[response.Size() - 1]);
	}
	else if (!connectionLost) {
		esyslog("EpgSync: Lost SVDRP connection to %s", *serverName);
		connectionLost = true;
	}
#endif
}

bool cEpgSyncThread::CmdLSTE(FILE *f, const char *Arg) {
	SvdrpCommand_v1_0 cmd;

	if (!Running())
		return false;

	Execute(cmd, Arg ? *cString::sprintf("LSTE %s", Arg) : "LSTE");
	if (connectionLost)
		return false;
	cLine *line = cmd.reply.First();
	if (cmd.responseCode == 550) {
		// "Channel not defined" or "No schedule found"
		return false;
	}
	else if (cmd.responseCode != 215 || !line) {
	        esyslog("EpgSync: LSTE error %hu %s", cmd.responseCode,
				line ? line->Text() : "");
		return false;
	}

	const cChannel* targetChannel = NULL;
	while (cmd.reply.Next(line)) {
		const char* s = line->Text();
		if (*s == 'C') {
			// new channel begins
			targetChannel = NULL;

			const char* p = skipspace(s + 1);
#if APIVERSNUM < 20301
			cChannel *c = Channels.GetByChannelID(tChannelID::FromString(p));
#else
			LOCK_CHANNELS_READ;
			const cChannel *c = Channels->GetByChannelID(tChannelID::FromString(p));
#endif
			bool cOk = IsType(c, (eChannelTypes) EpgSyncSetup.channelTypes);

			if (cOk && EpgSyncSetup.redirectChannels != rcmNameId) {
				// got acceptable channel by ID
				targetChannel = c;
			}
			else if (EpgSyncSetup.redirectChannels != rcmId) {
				// get channel by name
				p = strchr(p, ' ');
				if (p) {
					// got channel name
					p = skipspace(p);
					targetChannel = GetChannelByName(p, c, (eChannelTypes) EpgSyncSetup.channelTypes);
				}
				// fallback to channel with original ID
				if (!targetChannel && cOk)
					targetChannel = c;
			}

			if (targetChannel) {
				// generate channel header
				if (fputs("C ", f) < 0 ||
						fputs(targetChannel->GetChannelID().ToString(), f) < 0 ||
						fputs(" ", f) < 0 ||
						fputs(targetChannel->Name(), f) < 0 ||
						fputs("\n", f) < 0) {
					LOG_ERROR;
					return false;
				}
			}
		}
		else if (targetChannel) {
			// copy channel data
			if (fputs(s, f) < 0 || fputs("\n", f) < 0) {
				LOG_ERROR;
				return false;
			}
		}
		line = cmd.reply.Next(line);
	}
	return Running();
}

void cEpgSyncThread::AddSchedule(FILE *f, bool Replace) {
	rewind(f);

	if (!cSchedules::Read(f))
		esyslog("EpgSync: Error parsing EPG data");
#if APIVERSNUM >= 20301
	else if (Replace) {
		tImportedEvents events;
		rewind(f);
		GetImportedEvents(f, events);
		removedEvents += RemoveStaleEvents(events);
	}
#endif

	rewind(f);
	if (ftruncate(fileno(f), 0) < 0) {
		LOG_ERROR;
	}
}

cEpgSyncThread::cEpgSyncThread(): cThread("epgsync") {
	plugin = NULL;
	connectionLost = false;
	removedEvents = 0;
	// initialized to "now", so no scheduled sync right after VDR start
	// use syncOnStart option instead
	last = time(NULL);
}

cEpgSyncThread::~cEpgSyncThread() {
	Cancel(5);
}
