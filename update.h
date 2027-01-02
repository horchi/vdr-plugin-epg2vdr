/*
 * update.h: EPG2VDR plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 */

#pragma once

#include <map>
#include <set>
#include <mysql.h>
#include <atomic>
#include <queue>
#include <string>
#include <vector>

#include <vdr/status.h>

#include "lib/common.h"
#include "lib/db.h"
#include "lib/epgservice.h"
#include "lib/vdrlocks.h"
#include "lib/xml.h"

#include "epg2vdr.h"
#include "parameters.h"

#define EPGDNAME "epgd"

#ifndef VDR_ARGS_DIR
#  define VDR_ARGS_DIR "/etc/vdr/conf.d"
#endif

const int defaultSvdrpPort = 6419;

#if defined(APIVERSNUM) && APIVERSNUM < 20304
#error "VDR-2.3.4 API version or greater is required!"
#endif

//***************************************************************************
// Running Recording
//***************************************************************************

class cRunningRecording : public cListObject
{
   public:

      cRunningRecording(const cTimer* t, long did = na)
      {
         doneid = did;
         id = t->Id();
         remote = t->Remote() ? strdup(t->Remote()) : nullptr;
         aux = notNull(t->Aux());
         startTime = t->StartTime();
         stopTime = t->StopTime();
         file = notNull(t->File());
         recStart = time(0);
         if (t->Event())
            vps = t->HasFlags(tfVps) && t->Event()->Vps();
      }

      ~cRunningRecording()
      {
         free(remote);
      }

      void setInfo(const char* i) { info = notNull(i); }

      int id {0};           // use timer->Id(), timer->Remote and GetById instead of pointer to a timer
      char* remote {};
      time_t lastBreak {0};
      int finished {no};
      int failed {no};
      long doneid {0};
      std::string aux;
      std::string info;
      std::string file;
      std::string fileName; // recording directory, set at recording start
      time_t startTime {0};
      time_t stopTime {0};
      time_t recStart {0};  // time the recording actually started
      bool manual {false};  // timer not created by a search timer
      bool vps {false};
      bool resumed {false};      // resumed after VDR was stopped, has a gap
      bool interrupted {false};  // resumed and the gap is longer than tolerated (recMaxInterruption)
};

//***************************************************************************
// Event Details (Recording Info Files)
//***************************************************************************

class cEventDetails
{
   public:

      cEventDetails() {}
      ~cEventDetails() {}

      int getChanges() { return changes; }
      void clearChanges() { changes = 0; }

      void setValue(const char* name, const char* value);
      void setValue(const char* name, int value);

      int storeToFs(const char* path);
      int loadFromFs(const char* path, cDbRow* row, int doClear = yes);
      int updateByRow(cDbRow* row);
      int updateToRow(cDbRow* row);

      static int row2Xml(cDbRow* row, cXml* xml);

   private:

      int changes {0};
      std::map<std::string, std::string> values;

      static const char* fields[];
};

//***************************************************************************
// Update
//***************************************************************************

class cUpdate : public cThread, public cStatus, public cParameters
{
   public:

      enum MasterMode
      {
         mmAuto,
         mmYes,
         mmNo,

         mmCount
      };

      enum Event
      {
         evtUnknown = na,
         evtSwitchTimer,
      };

      cUpdate(cPluginEPG2VDR* aPlugin);
      ~cUpdate();

      // interface

      int init();
      int exit();

      void Stop();
      int isEpgdBusy()             { return epgdBusy; }
      time_t getNextEpgdUpdateAt() { return nextEpgdUpdateAt; }
      void triggerDbReconnect();
      int triggerEpgUpdate(int reload = no);
      int triggerRecUpdate();
      int commonRecFolderOptionChanged();
      int triggerStoreInfoFiles();
      void triggerTimerJobs();
      int triggerChannelsInit(int force = no);
      int triggerChannelsCheck();
      int triggerLogosCheck();
      void epgdStateChange(const char* state);
      void processRecordingStops();     // called by VDRs main thread (MainThreadHook)

   protected:

      // notifications from VDRs status interface

      // virtual void TimerChange(const cTimer* Timer, eTimerChange Change);
      virtual void Recording(const cDevice *Device, const char *Name, const char *FileName, bool On);
      virtual void ChannelSwitch(const cDevice *Device, int ChannelNumber, bool LiveView);

   private:

      struct SwitchTimer
      {
         long eventId;
         std::string channelId;
         time_t start;
         int notified;
      };

      // struct to store a recording action delieverd by the status interface

      struct RecordingAction
      {
         std::string name;
         std::string fileName;
         int cardIndex;
         bool on;
      };

      // bitmask of vdrs.channelsync

      enum ChannelSync
      {
         csUpdate = 0x01,    // add missing and update existing channels
         csSort   = 0x02,
         csDelete = 0x04,    // delete channels which are not in the list
         csForce  = 0x08     // delete once without limit, reset by checkChannelList()
      };

      struct ChannelListEntry
      {
         char type;          // 'G' group, 'C' channel
         std::string id;
         std::string name;
         int number;         // start number of the group
         std::string data;   // line of the channels.conf
         time_t updsp;
      };

      // functions

      int initDb();
      int exitDb();

      void Action(void);
      void processEvents();
      int isHandlerMaster();
      int updateChannelMap();
      int storeChannelList(int force);
      int checkChannelList();
      int initLogos();
      int checkLogos();
      int applyChannelList(const std::vector<ChannelListEntry>& list, int sync, const std::set<std::string>& timerChannels, std::string& state);
#if defined (APIVERSNUM) && (APIVERSNUM >= 20301)
      int syncChannels(cChannels* channels, const cTimers* timers, const std::vector<ChannelListEntry>& list, int sync,
                       const std::set<std::string>& timerChannels, std::string& state);
      bool isChannelInUse(const cChannels* channels, const cTimers* timers, const cChannel* channel);
      bool updateChannel(cChannel* channel, const cChannel* by, const std::string& data);
      int backupChannels(cChannels* channels);
#endif
      int getTunerCount();
      void updateVdrData();
      int updateRecFolderOption();
      int dbConnected(int force = no)
      { return connection && connection->isConnected() && (!force || connection->check() == success); }
      int checkConnection(int& timeout);
      bool stopping()              { return !loopActive || !Running(); }
      void setStep(const char* name);

      int refreshEpg(const char* channelid = 0, int maxTries = 5);
      int loadDvbEvents();
      cEvent* createEventFromRow(const cDbRow* row);
      int lookupVdrEventOf(int eId, const char* cId);
      void persistFullReload();
      int storePicturesToFs();
      int cleanupPictures();
      int getOsd2WebPort();
      int getSvdrpPort();

      tChannelID toChanID(const char* chanIdStr)
      {
         if (isEmpty(chanIdStr))
            return tChannelID::InvalidID;

         return tChannelID::FromString(chanIdStr);
      }

      // timer stuff

      int updateTimerTable();
      int performTimerJobs();
      int recordingChanged();
      int updateTimerDone(int timerid, int doneid, char state, const char* info = nullptr);
      int hasTimerChanged();
      int takeSwitchTimer();
      int checkSwitchTimer();

      // recording stuff

      int updateRecordingTable(int fullReload = no);
      int cleanupDeletedRecordings(int force = no);
      static bool recordingsScanActive();
      int updateRecordingDirectory(const char* name, int hierarchyLevels);
      int updatePendingRecordingInfoFiles();
      int performRecordingActions(bool final = false);
      int storeAllRecordingInfoFiles();
      int updateRecordingInfoFiles();

      // data

      cDbConnection* connection {};
      cPluginEPG2VDR* plugin {};
      int handlerMaster {no};
      std::atomic<int> loopActive {no};
      std::atomic<const char*> currentStep {"startup"};   // reported if the thread doesn't stop in time
      std::atomic<time_t> currentStepAt {0};
      time_t nextEpgdUpdateAt {0};
      time_t lastUpdateAt {0};
      time_t lastEventsUpdateAt {0};
      time_t lastRecordingDeleteAt {0};
      int lastRecordingCount {0};
      char* epgimagedir {};
      int withutf8 {no};
      cCondVar waitCondition;
      cMutex mutex;
      int fullreload {no};
      std::vector<std::string> addedChannels;   // added by the channellist, EPG not loaded yet
      char imageExtension[3+TB] {};

      cMutex timerMutex;
      cMutex swTimerMutex;
      int dbReconnectTriggered {no};
      int timerJobsUpdateTriggered {yes};
      int timerTableUpdateTriggered {yes};
      cStateKey timerStateKey;
      cStateKey channelsStateKey;
      int channelMapSynced {no};
      time_t channelMapSyncAt {0};
      int manualTrigger {no};
      int recordingStateChangedTrigger {yes};
      int recordingFullReloadTrigger {no};
      int storeAllRecordingInfoFilesTrigger {no};
      int updateRecFolderOptionTrigger {no};
      int switchTimerTrigger {no};
      int channelsInitTrigger {no};
      int channelsInitForce {no};
      int channelsCheckTrigger {yes};
      time_t channelsCheckAt {0};
      int logosCheckTrigger {yes};
      time_t logosCheckAt {0};
      cList<cRunningRecording> runningRecordings;
      cMutex runningRecMutex;

      Es::State epgdState {cEpgdState::esUnknown};
      int epgdBusy {yes};
      int eventsPending {no};
      int mainActPending {yes};
      const char* videoBasePath {};
      int timersTableMaxUpdsp {0};

      cDbTable* eventsDb {};
      cDbTable* useeventsDb {};
      cDbTable* fileDb {};
      cDbTable* imageDb {};
      cDbTable* imageRefDb {};
      cDbTable* episodeDb {};
      cDbTable* mapDb {};
      cDbTable* channelListDb {};
      cDbTable* channelLogoRelDb {};
      cDbTable* timerDb {};
      cDbTable* timerDoneDb {};
      cDbTable* vdrDb {};
      cDbTable* compDb {};
      cDbTable* recordingDirDb {};
      cDbTable* recordingListDb {};
      cDbTable* recordingImagesDb {};

      cDbStatement* selectMasterVdr {};
      cDbStatement* selectAllImages {};
      cDbStatement* selectUpdEvents {};
      cDbStatement* selectAllEvents {};
      cDbStatement* selectDvbEvents {};
      cDbStatement* selectMergedEvents {};
      cDbStatement* selectEventById {};
      cDbStatement* selectAllChannels {};
      cDbStatement* selectChannelById {};
      cDbStatement* markUnknownChannel {};
      cDbStatement* selectChannelsOfMap {};
      cDbStatement* updateChannelOfMap {};
      cDbStatement* selectChannelList {};
      cDbStatement* selectLogos {};
      cDbStatement* selectTimerChannels {};
      cDbStatement* selectComponentsOf {};
      cDbStatement* deleteTimer {};
      cDbStatement* selectMyTimer {};
      cDbStatement* selectRecordings {};
      cDbStatement* selectImagesOfRecording {};
      cDbStatement* selectRecForInfoUpdate {};
      cDbStatement* selectPendingTimerActions {};
      cDbStatement* selectSwitchTimerActions {};
      cDbStatement* selectTimerByEvent {};
      cDbStatement* selectTimerById {};
      cDbStatement* selectTimerByDoneId {};
      cDbStatement* selectMaxUpdSp {};

      cDbValue vdrEvtId;
      cDbValue extEvtId;
      cDbValue vdrStartTime;
      cDbValue extChannelId;
      cDbValue imageUpdSp;
      cDbValue imageSize;
      cDbValue imageSizeRec;
      cDbValue masterId;

      cDbValue* viewDescription {};
      cDbValue* viewMergeSource {};
      cDbValue* viewLongDescription {};

      // filled by the status interface (VDRs main thread), processed by our thread -> pendingRecMutex

      std::queue<std::string> pendingNewRecordings;        // recordings to store details (obsolete if pendingRecordingActions implemented finally)
      std::queue<RecordingAction> pendingRecordingActions; // recordings actions (start/stop)
      std::set<std::string> startedRecordings;             // directories of all recordings started since VDR is running
      std::map<std::string,int> resumedRecordings;         // directories of recordings resumed after a stop of VDR -> length of the gap [s]
      cMutex pendingRecMutex;

      // timers with a running recording to delete, done by VDRs main thread
      //  (cRecordControls isn't thread safe, see processRecordingStops())

      std::queue<int> pendingRecordingStops;               // timer ids
      cMutex recStopMutex;
      cCondVar recStopCondition;
      int stopRecordingByMainThread(int timerid);
      std::map<long,SwitchTimer> switchTimers;
      std::queue<int> eventHook;
      cMutex eventHookMutex;

      std::list<cTimerThread*> timerThreads;
      static void sendEvent(int event, void* userData);
      static const char* auxFields[];
};
