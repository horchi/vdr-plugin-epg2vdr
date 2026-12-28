/*
 * status.c: EPG2VDR plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 */

#include <sys/stat.h>
#include <algorithm>

#include <vdr/tools.h>
#include <vdr/menu.h>
#include <vdr/shutdown.h>

#include "update.h"
#include "ttools.h"

#if defined (APIVERSNUM) && APIVERSNUM < 20304
#  error "VDR-2.3.4 API version or greater is required!"
#endif

//***************************************************************************
// ----> Copied from epgsearch ;-)
//***************************************************************************

#define LOC_INDEXFILESUFFIX "/index"

bool IsPesRecording(const cRecording* pRecording)
{
#if VDRVERSNUM < 10703
  return true;
#else
  return pRecording && pRecording->IsPesRecording();
#endif
}

#if VDRVERSNUM < 10703

int RecLengthInSecs(const cRecording* pRecording)
{
   struct stat buf;
   cString fullname = cString::sprintf("%s%s", pRecording->FileName(), "/index.vdr");

   if (stat(fullname, &buf) == 0)
   {
      struct tIndex { int offset; uchar type; uchar number; short reserved; };
      int delta = buf.st_size % sizeof(tIndex);

      if (delta)
      {
         delta = sizeof(tIndex) - delta;
         tell(0, "ERROR: invalid file size (%ld) in '%s'", buf.st_size, *fullname);
      }

      return (buf.st_size + delta) / sizeof(tIndex) / SecondsToFrames(1);
   }

   return -1;
}

#else

struct tIndexTs
{
   uint64_t offset:40; // up to 1TB per file (not using off_t here - must definitely be exactly 64 bit!)
   int reserved:7;     // reserved for future use
   int independent:1;  // marks frames that can be displayed by themselves (for trick modes)
   uint16_t number:16; // up to 64K files per recording

   tIndexTs(off_t Offset, bool Independent, uint16_t Number)
   {
      offset = Offset;
      reserved = 0;
      independent = Independent;
      number = Number;
   }
};

int RecLengthInSecs(const cRecording* pRecording)
{
  struct stat buf;
  cString fullname = cString::sprintf("%s%s", pRecording->FileName(), IsPesRecording(pRecording) ? LOC_INDEXFILESUFFIX ".vdr" : LOC_INDEXFILESUFFIX);

  if (pRecording->FileName() && *fullname && access(fullname, R_OK) == 0 && stat(fullname, &buf) == 0)
  {
     double frames = buf.st_size ? (buf.st_size - 1) / sizeof(tIndexTs) + 1 : 0;
     double Seconds = 0;
     modf((frames + 0.5) / pRecording->FramesPerSecond(), &Seconds);
     return Seconds;
  }

  return -1;
}

#endif

//***************************************************************************
//  Copied from epgsearch ;-)  <----------
//***************************************************************************

//***************************************************************************
// Notifications from VDRs Status Interface
//***************************************************************************
// //***************************************************************************
// // Timers Change Notification
// //***************************************************************************

// void cUpdate::TimerChange(const cTimer* Timer, eTimerChange Change)
// {
//    if (!Epg2VdrConfig.shareInWeb)
//       return;

//    tell(1, "Timer changed, trigger update. Action was (%d)", Change);

//    timerTableUpdateTriggered = yes;
//    waitCondition.Broadcast();         // wakeup
// }

//***************************************************************************
// Resume Gap Of
//  - VDR continues a recording always with a further file, therefore the previous
//    one was written last when the recording was interrupted
//  returns the length of the gap in seconds or 'na' if the recording isn't a continued one
//***************************************************************************

static int resumeGapOf(const std::string& recDir)
{
   struct stat sb;
   time_t lastWrite {0};
   char file[20];

   for (int n = 1; n <= 65535; n++)
   {
      snprintf(file, sizeof(file), "/%05d.ts", n);

      if (stat((recDir + file).c_str(), &sb) != 0)
         return n > 2 ? std::max(0, (int)(time(0) - lastWrite)) : na;

      // the last file is the new one, keep the time of its predecessor

      snprintf(file, sizeof(file), "/%05d.ts", n+1);

      if (access((recDir + file).c_str(), F_OK) == 0)
         lastWrite = sb.st_mtime;
   }

   return na;
}

//***************************************************************************
// Recording Notification (cStatus::MsgRecording(....))
//***************************************************************************

void cUpdate::Recording(const cDevice* Device, const char* Name, const char* FileName, bool On)
{
   RecordingAction action;

   // Recording of 'Peter Hase' has 'started' [/srv/vdr/video.00/Peter_Hase/2014-10-08.11.05.18-0.rec]
   // Recording of '(null)' has 'stopped' [/srv/vdr/video.00/Peter_Hase/2014-10-08.11.05.18-0.rec]

   tell(1, "Recording of '%s' has '%s' [%s]", Name, On ? "started" : "stopped", FileName);

   // schedule this notification to perfrom it in our context not in the cStatus Interface context
   //  due to the needed list locks!

   action.name = notNull(Name, "");
   action.fileName = FileName;
   action.cardIndex = Device->CardIndex();
   action.on = On;

   // VDR continues a recording with a further file. Check it right now, later the
   //  file could also exist since the first one has reached its maximum size

   const int gap = On ? resumeGapOf(action.fileName) : na;

   {
      cMutexLock lock(&pendingRecMutex);   // the queues are processed by our thread
      pendingRecordingActions.push(action);

      // continued but not started by this run of VDR -> resumed after a stop (or crash) of VDR

      if (On && startedRecordings.insert(action.fileName).second && gap != na)
         resumedRecordings[action.fileName] = gap;

      if (On)
         pendingNewRecordings.push(FileName);
   }

   recordingStateChangedTrigger = yes;
   waitCondition.Broadcast();            // wakeup
}

//***************************************************************************
// Perform Pending Recording Notification
//  (got by cStatus::MsgRecording(....) above)
//***************************************************************************

int cUpdate::performRecordingActions(bool final)
{
   const int allowedBreakDuration {2};
   const int lateStartTolerance {60};      // seconds

   // VDR stops the running recordings on exit, even before it stops the plugins

   const bool exiting = final || ShutdownHandler.DoExit();

   // take the pending actions, the queue is filled by the status interface in an other thread

   std::queue<RecordingAction> actions;

   {
      cMutexLock lock(&pendingRecMutex);
      std::swap(actions, pendingRecordingActions);
   }

   // the last call, judge also a recording which is just in a break (its stop was already processed)

   if (final)
   {
      cMutexLock lock(&runningRecMutex);

      if (runningRecordings.First())
         actions.push({ "", "", na, false });
   }

   if (actions.empty())
      return done;

   // read the configured limits before locking the VDR lists (no DB access while holding them)

   long minCompletePct {98};
   long minCompletePctVps {90};
   long checkLateManualTimer {yes};
   long maxInterruption {60};              // seconds

   getParameter("epgd", "recCompleteMinPct", minCompletePct);
   getParameter("epgd", "recCompleteMinPctVps", minCompletePctVps);
   getParameter("epgd", "recCheckLateManualTimer", checkLateManualTimer);
   getParameter("epgd", "recMaxInterruption", maxInterruption);

   GET_TIMERS_READ(timers);           // get timers lock
   GET_RECORDINGS_READ(recordings);   // recordings lock

   while (!actions.empty())
   {
      cMutexLock lock(&runningRecMutex);

      RecordingAction action = actions.front();
      actions.pop();

      if (action.on && action.name.length())    // recording started ...
      {
         for (const cTimer* ti = timers->First(); ti; ti = timers->Next(ti))
         {
            if (!ti->Local())
               continue;

            if (ti->Recording())                     // timer nimmt gerade auf
            {
               cRunningRecording* recording {};

               // check if already known

               for (cRunningRecording* rr = runningRecordings.First(); rr;  rr = runningRecordings.Next(rr))
               {
                  if (ti->Id() == rr->id)
                  {
                     if (!rr->remote && !ti->Remote() || rr->remote && ti->Remote() && strcmp(rr->remote, ti->Remote()) == 0)
                     {
                        recording = rr;
                        break;
                     }
                  }
               }

               if (recording) // already handled -> a resume?!
               {
                  tell(1, "Info: Detected resume of '%s' on device %d", action.name.c_str(), action.cardIndex);
                  continue;
               }

               int doneid = na;
               contentOfTag(ti, "doneid", doneid);

               int autotimerid = na;
               contentOfTag(ti, "autotimerid", autotimerid);

               recording = new cRunningRecording(ti, doneid);
               recording->manual = autotimerid <= 0;

               // remember the recording directory of this timer, the length check at the
               //  end uses it (several recordings may stop at the same time)

               if (cRecordControl* rc = cRecordControls::GetRecordControl(ti))
                  recording->fileName = notNull(rc->FileName());

               // not known but resumed -> interrupted by a stop (or crash) of VDR

               int gap {0};

               {
                  cMutexLock lock(&pendingRecMutex);
                  auto it = resumedRecordings.find(recording->fileName);

                  if (it != resumedRecordings.end())
                  {
                     gap = it->second;
                     recording->resumed = true;
                     recording->interrupted = gap > maxInterruption;
                  }
               }

               runningRecordings.Add(recording);
               tell(1, "Info: Recording '%s' with doneid %d added to running list [%s]", action.name.c_str(), doneid,
                    recording->fileName.c_str());

               if (recording->resumed)
                  tell(1, "Info: Recording '%s' was interrupted for %d seconds by a stop of VDR, %s (limit %ld seconds)",
                       action.name.c_str(), gap, recording->interrupted ? "too long" : "tolerated", maxInterruption);
            }
         }

         cMutexLock lock(&pendingRecMutex);
         resumedRecordings.erase(action.fileName);
      }

      // recording stopped ...

      if (!action.on)
      {
         // loop over running recordings ..

         for (cRunningRecording* rr = runningRecordings.First(); rr;  rr = runningRecordings.Next(rr))
         {
            // VDR stops all ending recordings in one go, so the notifications of several
            //  recordings are pending here at the same time -> measure each recording by
            //  its own directory, not by the one of this notification (unknown: as before)

            const char* recFileName = rr->fileName.empty() ? action.fileName.c_str() : rr->fileName.c_str();
            const cRecording* pRecording = recordings->GetByName(recFileName);
            double recFraction {100.0};
            long timerLengthSecs {0};
            bool lengthReached {false};
            bool complete {false};
            bool startedLate {false};

            const cTimer* t = Timers->GetById(rr->id, rr->remote);

            if (t && t->Recording())
               continue;

            if (action.fileName.empty() && (rr->finished || rr->fileName.empty()))   // last call, see above
               continue;

            tell(2,"Info: Valid timer for recording '%s' on Server '%s'", rr->file.c_str(), rr->remote);
            timerLengthSecs = rr->stopTime - rr->startTime;

            // manual timer started after its start time (e.g. created while the event was already running)
            //  -> if configured, check the length only against the time from the recording start on

            if (!checkLateManualTimer && rr->manual && !rr->resumed && rr->recStart > rr->startTime + lateStartTolerance && rr->recStart < rr->stopTime)
            {
               startedLate = true;
               timerLengthSecs = rr->stopTime - rr->recStart;
               tell(1, "Info: Manual timer '%s' started %ld minutes late, checking recorded length from its start on",
                    rr->file.c_str(), (rr->recStart - rr->startTime) / 60);
            }

            if (pRecording && timerLengthSecs)
            {
               int recLen = RecLengthInSecs(pRecording);
               recFraction = double(recLen) * 100.0 / timerLengthSecs;
            }

            // assure timer has reached it's end or at least the configured part (default 90% vps / 98%) was recorded

            lengthReached = recFraction >= (rr->vps ? minCompletePctVps : minCompletePct);

            // interrupted by a stop of VDR for longer than tolerated -> not complete, regardless of the length

            complete = lengthReached && !rr->interrupted;

            if (complete)
               tell(1, "Info: Finished (%d) '%s'; recorded %d%%; VPS %s", getTimerIdOf(rr->aux.c_str()),
                    rr->file.c_str(), (int)round(recFraction), rr->vps ? "Yes": "No");
            else
               tell(1, "Info: Finished (%d) '%s' (not complete! - recorded only %d%%); VPS %s", getTimerIdOf(rr->aux.c_str()),
                    rr->file.c_str(), (int)round(recFraction), rr->vps ? "Yes": "No");

            if (lengthReached)
               rr->lastBreak = 0;         // reset break
            else if (!rr->lastBreak)
               rr->lastBreak = time(0);   // store first break

            // exiting: VDR has stopped the running recordings since it is going to exit, the
            //  incomplete ones have failed. Without this the state would remain open if VDR isn't started
            //  again before their end. If VDR resumes them in time recordingChanged() takes it back

            if (!rr->lastBreak || exiting || time(0) - rr->lastBreak > allowedBreakDuration || time(0) >= rr->stopTime)
            {
               const char* reason = "";

               if (rr->interrupted)
                  reason = ", interrupted by a stop of VDR";
               else if (!complete && exiting && time(0) < rr->stopTime)
                  reason = ", VDR stopped";
               else if (startedLate)
                  reason = ", started late";

               char* infoTxt;
               asprintf(&infoTxt, "Recording '%s' finished - %s complete (%d%%%s)", rr->file.c_str(), complete ? "" : "NOT",
                        (int)round(recFraction), reason);
               tell(1, "Info: %s", infoTxt);
               rr->finished = yes;
               rr->failed = !complete;
               rr->setInfo(infoTxt);
               free(infoTxt);
            }
         }
      }

      /*
      if (!action.on)
      {
         // loop over running recordings ..

         for (cRunningRecording* rr = runningRecordings.First(); rr;  rr = runningRecordings.Next(rr))
         {
            const cRecording* pRecording = recordings->GetByName(action.fileName.c_str());
            const cTimer* pendingTimer = 0;
            double recFraction = 100.0;
            long timerLengthSecs = 0;
            bool vpsUsed = false;

            pendingTimer = Timers->GetById(rr->id, rr->remote);

            if (pendingTimer)
            {
               bool complete {false};

               tell(2,"Info: valid timer for recording '%s' on Server '%s'", pendingTimer->File(), pendingTimer->Remote());
               timerLengthSecs = pendingTimer->StopTime() - pendingTimer->StartTime();

               if (pendingTimer->Event())
               {
                  tell(2,"Info: valid event for recording '%s'", pendingTimer->File());
                  tell(2,"Info: pendingTimer->Event()->Vps() (%ld)", pendingTimer->Event()->Vps());
                  vpsUsed = pendingTimer->HasFlags(tfVps) && pendingTimer->Event()->Vps();
               }
               else
               {
                  tell(2,"Info: No event for recording '%s'", pendingTimer->File());
               }

               // still recording :o ?

               if (pendingTimer->Recording())
                  continue;

               if (pRecording && timerLengthSecs)
               {
                  int recLen = RecLengthInSecs(pRecording);
                  recFraction = double(recLen) * 100.0 / timerLengthSecs;
               }

               // assure timer has reached it's end or at least 90% (vps) / 98% were recorded

               complete = recFraction >= (vpsUsed ? 90 : 98);

               if (complete)
                  tell(1, "Info: Finished (%d) '%s'; recorded %d%%; VPS %s", getTimerIdOf(rr->aux.c_str()),
                     pendingTimer->File(), (int)round(recFraction), vpsUsed ? "Yes": "No");
               else
                  tell(1, "Info: Finished (%d) '%s' (not complete! - recorded only %d%%); VPS %s", getTimerIdOf(rr->aux.c_str()),
                       pendingTimer->File(), (int)round(recFraction), vpsUsed ? "Yes": "No");

               if (complete)
                  rr->lastBreak = 0;         // reset break
               else if (!rr->lastBreak)
                  rr->lastBreak = time(0);   // store first break

               if (!rr->lastBreak || time(0) - rr->lastBreak > allowedBreakDuration || time(0) >= pendingTimer->StopTime())
               {
                  char* infoTxt;

                  asprintf(&infoTxt, "Recording '%s' finished - %s complete (%d%%)",
                           pendingTimer->File(), complete ? "" : "NOT", (int)round(recFraction));

                  tell(1, "Info: %s", infoTxt);

                  rr->finished = yes;
                  rr->failed = !complete;
                  rr->setInfo(infoTxt);

                  free(infoTxt);
               }
            }
            else
            {
               tell(1, "Info: No timer for id '%d' found", rr->id);
            }
         }
      }
      */
   }

   return done;
}

//***************************************************************************
// Channel Switch Notification
//***************************************************************************

void cUpdate::ChannelSwitch(const cDevice* Device, int ChannelNumber, bool LiveView)
{
   // to be implemented ... ???
}
