/*
 * channellist.c: EPG2VDR plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 */

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include <vdr/device.h>
#include <vdr/osd.h>
#include <vdr/tools.h>

#include "logofiles.h"
#include "update.h"

// group for channels of this VDR which are not part of the central list

#define LOCAL_GROUP "Lokal"

// don't delete more than this without explicit confirmation (csForce)

static const size_t maxDeletes {5};
static const size_t maxDeletePercent {25};

// the source of a channel id, e.g. S19.2E

static std::string sourceOf(const std::string& id)
{
   return id.substr(0, id.find('-'));
}

// append the VDR setup option 'UpdateChannels' to the sync state (shown by the web frontend)

static std::string withMode(const std::string& state)
{
   size_t p = std::min(state.find(" mode="), state.find(" auto="));       // 'auto' of older versions

   return state.substr(0, p) + " mode=" + std::to_string(Setup.UpdateChannels);
}

//***************************************************************************
// Store Channel List
//  - initialize the channellist table by the channels (and groups) of this VDR
//  - a filled table (maintained by the web frontend) is replaced only with 'force'
//***************************************************************************

int cUpdate::storeChannelList(int force)
{
#if defined (APIVERSNUM) && (APIVERSNUM >= 20301)

   struct Entry
   {
      char type;
      std::string id;
      std::string name;
      int number;
      std::string data;
   };

   std::vector<Entry> entries;
   int channelCount {0};
   int storedCount {0};

   if (channelListDb->countWhere("", storedCount) != success)
      return fail;

   if (storedCount && !force)
   {
      tell(0, "Warning: Channellist not stored, there is already one (%d entries), use 'CHANNELSINIT FORCE' to replace it", storedCount);
      return fail;
   }

   // copy the VDR channels, don't hold the lock during database access

   {
      LOCK_CHANNELS_READ;

      for (const cChannel* channel = Channels->First(); channel; channel = Channels->Next(channel))
      {
         const char* name = notNull(channel->Name(), "");
         std::string data = (const char*)channel->ToText();

         if (channel->GroupSep())
            entries.push_back({ 'G', "", name, channel->Number(), data });
         else
         {
            entries.push_back({ 'C', (const char*)channel->GetChannelID().ToString(), name, 0, data });
            channelCount++;
         }
      }
   }

   // never replace the list by an empty one

   if (!channelCount)
   {
      tell(0, "Warning: Channellist not stored, this VDR has no channels");
      return fail;
   }

   const size_t maxData = channelListDb->getField("DATA")->getSize();
   int pos {0};

   connection->startTransaction();

   // without 'force' only insert, if the list was filled in the meantime the insert fails (duplicate key)

   int status = force ? channelListDb->truncate() : success;

   for (const auto& e : entries)
   {
      if (status != success)
         break;

      if (stopping())                     // VDR is stopping -> rollback below
      {
         tell(0, "Info: Storing the channellist aborted, thread stopping");
         status = fail;
         break;
      }

      if (e.data.length() > maxData)      // would be cut, the line is useless then
      {
         tell(0, "Error: Channellist, data of channel '%s' too long (%zu)", e.name.c_str(), e.data.length());
         status = fail;
         break;
      }

      channelListDb->clear();
      channelListDb->setValue("POS", ++pos);
      channelListDb->setCharValue("TYPE", e.type);
      channelListDb->setValue("CHANNELID", e.id.c_str());
      channelListDb->setValue("NAME", e.name.c_str());
      channelListDb->setValue("NUMBER", e.number);
      channelListDb->setValue("DATA", e.data.c_str());
      status = channelListDb->insert();
   }

   if (status != success)
   {
      connection->rollback();
      tell(0, "Error: Storing the channellist failed, kept the old one");
      return fail;
   }

   connection->commit();
   tell(0, "Channellist: Stored %d channels and %zu groups", channelCount, entries.size() - channelCount);

   return success;

#else

   tell(0, "Error: Channellist needs at least VDR 2.3.1");
   return fail;

#endif
}

//***************************************************************************
// Check Channel List
//  - apply the central channel list if enabled for this VDR and if there is
//    a released version (epgd/channelListVersion) not applied yet
//***************************************************************************

int cUpdate::checkChannelList()
{
#if defined (APIVERSNUM) && (APIVERSNUM >= 20301)

   if (!channelsCheckTrigger && channelsCheckAt + 5*tmeSecondsPerMinute > time(0))
      return done;

   channelsCheckTrigger = no;
   channelsCheckAt = time(0);

   vdrDb->clear();
   vdrDb->setValue("UUID", Epg2VdrConfig.uuid);

   if (!vdrDb->find())
      return fail;

   int sync = vdrDb->getIntValue("CHANNELSYNC");
   long applied = vdrDb->getIntValue("CHANNELLISTVER");
   const std::string lastState = notNull(vdrDb->getStrValue("CHANNELSYNCSTATE"), "");
   long version {0};

   vdrDb->reset();

   if (!(sync & (csUpdate | csSort | csDelete)))
      return done;

   // channels which could not be deleted since they were in use -> try again

   size_t deferredPos = lastState.find(" deferred=");
   const bool retry = (sync & csDelete) && deferredPos != std::string::npos && atoi(lastState.c_str() + deferredPos + 10) > 0;

   // version and list have to fit together -> read both in one transaction

   std::vector<ChannelListEntry> list;

   connection->startTransaction();
   getParameter("epgd", "channelListVersion", version);

   if (version > 0 && (version != applied || retry))
   {
      channelListDb->clear();

      for (int f = selectChannelList->find(); f && !stopping(); f = selectChannelList->fetch())
         list.push_back({ *notNull(channelListDb->getStrValue("TYPE"), ""),
                          notNull(channelListDb->getStrValue("CHANNELID"), ""),
                          notNull(channelListDb->getStrValue("NAME"), ""),
                          (int)channelListDb->getIntValue("NUMBER"),
                          notNull(channelListDb->getStrValue("DATA"), ""),
                          (time_t)channelListDb->getIntValue("UPDSP") });

      selectChannelList->freeResult();
   }

   connection->commit();

   if (stopping())                        // never apply an incomplete list, the version stays pending
      return fail;

   if (version <= 0)
      return done;

   if (version == applied && !retry)
   {
      // nothing to apply, but the setup of the VDR may be changed in the meantime

      if (!lastState.empty() && withMode(lastState) != lastState)
      {
         vdrDb->clear();
         vdrDb->setValue("UUID", Epg2VdrConfig.uuid);

         if (vdrDb->find())
         {
            vdrDb->setValue("CHANNELSYNCSTATE", withMode(lastState).c_str());
            vdrDb->store();
         }

         vdrDb->reset();
      }

      return done;
   }

   // list replaced (CHANNELSINIT FORCE) but not yet released by the web frontend

   for (const auto& e : list)
   {
      if (e.updsp > version)
      {
         tell(1, "Channellist: Changed since version %ld and not released yet, waiting", version);
         return done;
      }
   }

   // channels of timers which are not yet taken over by this VDR

   std::set<std::string> timerChannels;

   if (sync & csDelete)
   {
      timerDb->clear();
      timerDb->setValue("VDRUUID", Epg2VdrConfig.uuid);

      for (int f = selectTimerChannels->find(); f && !stopping(); f = selectTimerChannels->fetch())
         timerChannels.insert(notNull(timerDb->getStrValue("CHANNELID"), ""));

      selectTimerChannels->freeResult();

      if (!dbConnected() || stopping())   // never delete without knowing the timers
         return fail;
   }

   tell(version == applied ? 2 : 0, "Channellist: Apply version %ld (%zu entries), last applied version was %ld", version, list.size(), applied);

   std::string state;
   int status = applyChannelList(list, sync, timerChannels, state);

   state = withMode(state);

   if (status == ignore)                  // lists are locked, try again with the next loop
   {
      channelsCheckTrigger = yes;
      return done;
   }

   if (version == applied && state == lastState)
      return status;                      // retry, nothing changed

   tell(0, "Channellist: Version %ld %s: %s", version, status == success ? "applied" : "NOT applied", state.c_str());

   // store the result, on failure keep the version -> retry with the next check

   vdrDb->clear();
   vdrDb->setValue("UUID", Epg2VdrConfig.uuid);

   if (vdrDb->find())
   {
      if (status == success)
         vdrDb->setValue("CHANNELLISTVER", version);

      if (sync & csForce)
         vdrDb->setValue("CHANNELSYNC", sync & ~csForce);

      vdrDb->setValue("CHANNELSYNCSTATE", state.c_str());
      vdrDb->store();
   }

   vdrDb->reset();

   return status;

#else

   return done;

#endif
}

//***************************************************************************
// Apply Channel List
//  - csUpdate: add missing channels and update existing ones
//  - csSort: sort the channels and groups of this VDR like the list, channels which
//     are not in the list are moved to the group LOCAL_GROUP at the end
//  - csDelete: delete channels which are not in the list, only those of a source which is
//     part of the list, used ones are kept (state 'deferred') and too many are refused ('blocked')
//  - the channel objects are kept, therefore the pointers of the timers are still valid
//
//  returns 'ignore' if the lists of the VDR are locked
//***************************************************************************

int cUpdate::applyChannelList(const std::vector<ChannelListEntry>& list, int sync, const std::set<std::string>& timerChannels, std::string& state)
{
#if defined (APIVERSNUM) && (APIVERSNUM >= 20301)

   // lock sequence: Timers -> Channels, the timers to keep them in sync with the channels

   cStateKey timersKey;
   cStateKey channelsKey;

   const cTimers* timers = cTimers::GetTimersRead(timersKey, 500/*ms*/);

   if (!timers)
   {
      tell(1, "Channellist: Can't get lock on timers, retrying");
      return ignore;
   }

   cChannels* channels = cChannels::GetChannelsWrite(channelsKey, 500/*ms*/);

   if (!channels)
   {
      timersKey.Remove();
      tell(1, "Channellist: Can't get lock on channels, retrying");
      return ignore;
   }

   channels->SetExplicitModify();         // modified only by SetModified() below

   int status = syncChannels(channels, timers, list, sync, timerChannels, state);

   channelsKey.Remove();
   timersKey.Remove();

   return status;

#else

   return fail;

#endif
}

//***************************************************************************
// Sync Channels
//***************************************************************************

#if defined (APIVERSNUM) && (APIVERSNUM >= 20301)

int cUpdate::syncChannels(cChannels* channels, const cTimers* timers, const std::vector<ChannelListEntry>& list, int sync,
                          const std::set<std::string>& timerChannels, std::string& state)
{
   struct Update
   {
      cChannel* channel;
      std::unique_ptr<cChannel> by;
      const ChannelListEntry* entry;
   };

   struct Added
   {
      cChannel* channel;
      const ChannelListEntry* group;
   };

   std::vector<cChannel*> current;                    // actual order
   std::vector<cChannel*> target;                     // new order
   std::map<std::string,cChannel*> byId;
   std::multimap<std::string,cChannel*> separators;
   std::map<int,bool> sources;                        // source usable by this VDR?
   std::vector<cChannel*> created;                    // new objects, to be deleted on failure
   std::vector<Added> added;
   std::vector<Update> updates;
   std::vector<std::pair<cChannel*,int>> numbers;     // start numbers of the groups
   int missing {0};
   int foreign {0};
   int invalid {0};

   for (cChannel* channel = channels->First(); channel; channel = channels->Next(channel))
   {
      current.push_back(channel);

      if (channel->GroupSep())
         separators.insert({ notNull(channel->Name(), ""), channel });
      else
      {
         byId[(const char*)channel->GetChannelID().ToString()] = channel;
         sources[channel->Source()] = true;
      }
   }

   auto discard = [&]()
   {
      for (auto c : created)
         delete c;
   };

   auto isUsable = [&](int source)
   {
      auto it = sources.find(source);

      if (it != sources.end())
         return it->second;

      bool usable {false};

      for (int i = 0; i < cDevice::NumDevices() && !usable; i++)
      {
         const cDevice* device = cDevice::GetDevice(i);
         usable = device && device->ProvidesSource(source);
      }

      sources[source] = usable;

      return usable;
   };

   // #1 create missing channels and check for changes, nothing is applied to the VDR here

   if (sync & csUpdate)
   {
      const ChannelListEntry* group {};
      std::set<std::string> done;

      for (const auto& e : list)
      {
         if (e.type == 'G')
         {
            group = &e;
            continue;
         }

         if (!done.insert(e.id).second)
            continue;                                 // more than once in the list

         std::unique_ptr<cChannel> by(new cChannel());

         if (!by->Parse(e.data.c_str()) || by->GroupSep() || e.id != (const char*)by->GetChannelID().ToString())
         {
            tell(0, "Warning: Channellist, ignoring invalid data of channel '%s' (%s)", e.name.c_str(), e.id.c_str());
            invalid++;
            continue;
         }

         auto it = byId.find(e.id);

         if (it != byId.end())
         {
            cChannel test(*it->second);
            test.SetNumber(0);                        // without number the setters don't log

            if (updateChannel(&test, by.get(), e.data))
               updates.push_back({ it->second, std::move(by), &e });

            continue;
         }

         if (!isUsable(by->Source()))
         {
            foreign++;
            continue;
         }

         cChannel* channel = by.release();

         created.push_back(channel);
         added.push_back({ channel, group });
         byId[e.id] = channel;
      }
   }

   // channels to be deleted

   std::set<const cChannel*> removed;
   int deferred {0};
   size_t blocked {0};

   if (sync & csDelete)
   {
      std::set<std::string> listIds;
      std::set<std::string> listSources;
      size_t total {0};

      for (const auto& e : list)
      {
         if (e.type == 'G')
            continue;

         listIds.insert(e.id);
         listSources.insert(sourceOf(e.id));
      }

      for (auto channel : current)
      {
         if (channel->GroupSep())
            continue;

         const std::string id = (const char*)channel->GetChannelID().ToString();

         total++;

         if (listIds.count(id) || !listSources.count(sourceOf(id)))
            continue;

         if (timerChannels.count(id) || isChannelInUse(channels, timers, channel))
            deferred++;
         else
            removed.insert(channel);
      }

      if (!(sync & csForce) && removed.size() > maxDeletes && removed.size() * 100 > total * maxDeletePercent)
      {
         blocked = removed.size();
         removed.clear();
      }
   }

   // take the separator with the same name or create a new one

   auto addSeparator = [&](const std::string& name, int number, const std::string& data)
   {
      cChannel* separator {};
      auto it = separators.find(name);

      if (it != separators.end())
      {
         separator = it->second;
         separators.erase(it);
      }
      else
      {
         separator = new cChannel();
         separator->Parse(data.c_str());
         created.push_back(separator);
      }

      target.push_back(separator);
      numbers.push_back({ separator, number });
   };

   // #2 the new order

   int listed {0};
   int local {0};
   std::set<const cChannel*> unused;

   if (sync & csSort)
   {
      // channels in the order of the list, a group only if this VDR has at least one of its
      //  channels (or if it is empty in the list too)

      std::set<const cChannel*> placed;
      const ChannelListEntry* group {};
      bool groupHasEntries {false};

      auto flushEmptyGroup = [&]()
      {
         if (group && !groupHasEntries)
            addSeparator(group->name, group->number, group->data);

         group = nullptr;
      };

      for (const auto& e : list)
      {
         if (e.type == 'G')
         {
            flushEmptyGroup();
            group = &e;
            groupHasEntries = false;
            continue;
         }

         groupHasEntries = true;

         auto it = byId.find(e.id);

         if (it == byId.end())
         {
            missing++;
            continue;
         }

         if (!placed.insert(it->second).second)
            continue;                                 // more than once in the list

         if (group)
         {
            addSeparator(group->name, group->number, group->data);
            group = nullptr;
         }

         target.push_back(it->second);
         listed++;
      }

      flushEmptyGroup();

      // channels which are not in the list

      for (auto channel : current)
      {
         if (channel->GroupSep() || placed.count(channel) || removed.count(channel))
            continue;

         if (!local++)
            addSeparator(LOCAL_GROUP, 0, ":" LOCAL_GROUP);

         target.push_back(channel);
      }

      for (const auto& s : separators)
         unused.insert(s.second);
   }
   else
   {
      // keep the order of this VDR, new channels to the end of their group (new groups to the end)

      for (const auto& e : list)
      {
         if (e.type != 'G')
            byId.count(e.id) ? listed++ : missing++;
      }

      std::copy_if(current.begin(), current.end(), std::back_inserter(target),
                   [&](const cChannel* c) { return !removed.count(c); });

      for (const auto& a : added)
      {
         const std::string name = a.group ? a.group->name : LOCAL_GROUP;

         auto it = std::find_if(target.begin(), target.end(), [&](const cChannel* c)
            { return c->GroupSep() && name == notNull(c->Name(), ""); });

         if (it == target.end())
         {
            addSeparator(name, a.group ? a.group->number : 0, a.group ? a.group->data : ":" LOCAL_GROUP);
            target.push_back(a.channel);
            continue;
         }

         it = std::find_if(it + 1, target.end(), [](const cChannel* c) { return c->GroupSep(); });
         target.insert(it, a.channel);
      }
   }

   if (!listed)
   {
      discard();
      state = "error=nomatch";                        // empty list or list of a foreign source
      return fail;
   }

   state = "sorted=" + std::to_string(sync & csSort ? listed : 0) + " missing=" + std::to_string(missing)
      + " local=" + std::to_string(local);

   if (sync & csUpdate)
   {
      state += " added=" + std::to_string(added.size()) + " updated=" + std::to_string(updates.size())
         + " foreign=" + std::to_string(foreign) + " invalid=" + std::to_string(invalid);
   }

   if (sync & csDelete)
   {
      state += " deleted=" + std::to_string(removed.size()) + " deferred=" + std::to_string(deferred)
         + " blocked=" + std::to_string(blocked);
   }

   // #3 anything to do?

   bool reorder = target != current;

   for (const auto& n : numbers)
      reorder = reorder || n.first->Number() != n.second;

   if (!reorder && updates.empty())
      return success;                                 // 'created' is empty here

   if (backupChannels(channels) != success)
   {
      discard();
      state = "error=backup";
      return fail;
   }

   // #4 apply

   if (reorder)
   {
      // the number of the current channel may change, the channel itself not -> no need to switch

      int currentNumber = cDevice::CurrentChannel();
      const cChannel* currentChannel = channels->GetByNumber(currentNumber);

      // base class methods to add/remove without deleting the object

      cListBase* base = channels;

      for (auto channel : current)
      {
         if (!removed.count(channel))
         {
            base->Del(channel, unused.count(channel) > 0);  // deleted ones go to VDRs garbage collector
            continue;
         }

         tell(1, "Channellist: Delete channel %d '%s' (%s)", channel->Number(), channel->Name(),
              (const char*)channel->GetChannelID().ToString());

         for (auto c : target)
         {
            c->DelLinkChannel(channel);

            if (c->RefChannel() == channel)
               c->SetRefChannel(nullptr);
         }

         channels->Del(channel);
      }

      for (auto channel : target)
         base->Add(channel);

      for (const auto& n : numbers)
         n.first->SetNumber(n.second);

      channels->ReNumber();

      if (currentChannel && currentChannel->Number() != currentNumber)
      {
         tell(1, "Channellist: Number of the current channel '%s' changed from %d to %d",
              currentChannel->Name(), currentNumber, currentChannel->Number());
         cDevice::SetCurrentChannel(currentChannel->Number());
      }
   }

   // VDR takes care of running receivers and live view, see cChannel::Modification()

   for (const auto& u : updates)
   {
      tell(1, "Channellist: Update channel '%s' (%s)", u.entry->name.c_str(), u.entry->id.c_str());
      updateChannel(u.channel, u.by.get(), u.entry->data);
   }

   for (const auto& a : added)
   {
      tell(1, "Channellist: Added channel %d '%s'", a.channel->Number(), a.channel->Name());
      addedChannels.push_back((const char*)a.channel->GetChannelID().ToString());
   }

   channels->SetModifiedByUser();
   channels->SetModified();

   return success;
}

//***************************************************************************
// Is Channel In Use
//  - some plugins (e.g. the streamdev server) keep the pointer of a channel while they are
//    receiving it and open menus those of the displayed ones, a deleted channel is
//    dropped by VDR after some seconds
//***************************************************************************

bool cUpdate::isChannelInUse(const cChannels* channels, const cTimers* timers, const cChannel* channel)
{
   if (cOsd::IsOpen() || timers->UsesChannel(channel) || channels->GetByNumber(cDevice::CurrentChannel()) == channel)
      return true;

   for (int i = 0; i < cDevice::NumDevices(); i++)
   {
      const cDevice* device = cDevice::GetDevice(i);

      if (device && device->Receiving() && device->IsTunedToTransponder(channel))
         return true;
   }

   return false;
}

//***************************************************************************
// Update Channel
//  - only the settings which are not maintained by VDR itself (setup option 'UpdateChannels'),
//    its values are newer than those of the list
//  returns true if something changed
//***************************************************************************

bool cUpdate::updateChannel(cChannel* channel, const cChannel* by, const std::string& data)
{
   const int mode = Setup.UpdateChannels;
   bool changed {false};

   if (mode < 5)
      changed |= channel->SetTransponderData(by->Source(), by->Frequency(), by->Srate(), by->Parameters());

   // names, not by->Name() since this may contain the source

   if (mode == 0 || mode == 2)
   {
      std::string name = data.substr(0, data.find(':'));
      std::string shortName;
      std::string provider;
      size_t p;

      std::replace(name.begin(), name.end(), '|', ':');

      if ((p = name.find(';')) != std::string::npos)
      {
         provider = name.substr(p+1);
         name.erase(p);
      }

      if ((p = name.rfind(',')) != std::string::npos)
      {
         shortName = name.substr(p+1);
         name.erase(p);
      }

      changed |= channel->SetName(name.c_str(), shortName.c_str(), provider.c_str());
   }

   if (mode < 2 || (!channel->Vpid() && !channel->Apid(0) && !channel->Dpid(0)))
   {
#if defined (APIVERSNUM) && (APIVERSNUM >= 30014)
      typedef char (*Langs)[MAXLANGCODE2];

      changed |= channel->SetPids(by->Vpid(), by->Ppid(), by->Vtype(),
                                  const_cast<int*>(by->Apids()), const_cast<int*>(by->Atypes()), const_cast<Langs>(by->Alangs()),
                                  const_cast<int*>(by->Dpids()), const_cast<int*>(by->Dtypes()), const_cast<Langs>(by->Dlangs()),
                                  const_cast<int*>(by->Spids()), const_cast<Langs>(by->Slangs()), by->Tpid());
#else
      // VDR < 2.8.3 offers access only to the single types and languages

      int atypes[MAXAPIDS+1] {};
      int dtypes[MAXDPIDS+1] {};
      char alangs[MAXAPIDS][MAXLANGCODE2] {};
      char dlangs[MAXDPIDS][MAXLANGCODE2] {};
      char slangs[MAXSPIDS][MAXLANGCODE2] {};

      for (int i = 0; i < MAXAPIDS; i++)
      {
         atypes[i] = by->Atype(i);
         strn0cpy(alangs[i], by->Alang(i), MAXLANGCODE2);
      }

      for (int i = 0; i < MAXDPIDS; i++)
      {
         dtypes[i] = by->Dtype(i);
         strn0cpy(dlangs[i], by->Dlang(i), MAXLANGCODE2);
      }

      for (int i = 0; i < MAXSPIDS; i++)
         strn0cpy(slangs[i], by->Slang(i), MAXLANGCODE2);

      changed |= channel->SetPids(by->Vpid(), by->Ppid(), by->Vtype(),
                                  const_cast<int*>(by->Apids()), atypes, alangs,
                                  const_cast<int*>(by->Dpids()), dtypes, dlangs,
                                  const_cast<int*>(by->Spids()), slangs, by->Tpid());
#endif

      if (!by->Ca() || by->Ca() > CA_USER_MAX)        // others are bound to the devices of a VDR
         changed |= channel->SetCaIds(by->Caids());
   }

   return changed;
}

//***************************************************************************
// Backup Channels
//***************************************************************************

int cUpdate::backupChannels(cChannels* channels)
{
   std::string path = std::string(notNull(channels->FileName(), "")) + ".epg2vdr.bak";
   rename(path.c_str(), (path + ".1").c_str());       // keep the previous one, may not exist
   FILE* f = fopen(path.c_str(), "w");

   if (!f)
   {
      tell(0, "Error: Channellist, can't write '%s' (%s)", path.c_str(), strerror(errno));
      return fail;
   }

   bool ok {true};

   for (const cChannel* channel = channels->First(); channel && ok; channel = channels->Next(channel))
      ok = fprintf(f, "%s\n", (const char*)channel->ToText()) > 0;

   if (fclose(f) != 0)
      ok = false;

   if (!ok)
      tell(0, "Error: Channellist, writing '%s' failed", path.c_str());

   return ok ? success : fail;
}

#endif

//***************************************************************************
// Init Logos
//  - the table and the columns of the logos are created by the epgd, an older one doesn't
//    know them -> everything else has to work without, therefore they are not part of the
//    common init and the columns of the vdrs table are not in our dictionary
//***************************************************************************

int cUpdate::initLogos()
{
   if (selectLogos)
      return success;

   int count {0};

   if (connection->query("select count(*) from information_schema.columns where table_schema = '%s' and "
                         "((table_name = 'vdrs' and column_name in ('logosync','logodir','logover','logostate')) or "
                         " (table_name = 'channellogorel' and column_name = 'image'))", connection->getName()) != success)
      return fail;

   if (MYSQL_RES* result = mysql_store_result(connection->getMySql()))
   {
      if (MYSQL_ROW row = mysql_fetch_row(result))
         count = atoi(notNull(row[0], "0"));

      mysql_free_result(result);
   }

   if (count != 5)
      return fail;

   delete channelLogoRelDb;
   channelLogoRelDb = new cDbTable(connection, "channellogorel");

   if (channelLogoRelDb->open() != success)
      return fail;

   // select channelid
   //   from channellogorel
   //   order by channelid

   cDbStatement* select = new cDbStatement(channelLogoRelDb);

   select->build("select ");
   select->bind("CHANNELID", cDBS::bndOut);
   select->build(" from %s order by %s", channelLogoRelDb->TableName(), channelLogoRelDb->getField("CHANNELID")->getDbName());

   if (select->prepare() != success)
   {
      delete select;
      return fail;
   }

   selectLogos = select;

   return success;
}

//***************************************************************************
// Check Logos
//  - write the released channel logos if enabled for this VDR and if there is
//    a version (epgd/channelLogoVersion) not applied yet
//***************************************************************************

int cUpdate::checkLogos()
{
   if (!logosCheckTrigger && logosCheckAt + 5*tmeSecondsPerMinute > time(0))
      return done;

   logosCheckTrigger = no;
   logosCheckAt = time(0);

   if (initLogos() != success)            // epgd too old
      return done;

   int sync {0};
   long applied {0};
   long version {0};
   std::string lastState;
   std::string dir;
   bool found {false};
   const std::string uuid = connection->escapeSqlString(Epg2VdrConfig.uuid);

   if (connection->query("select logosync, logover, logostate, logodir from vdrs where uuid = '%s'", uuid.c_str()) != success)
      return fail;

   if (MYSQL_RES* result = mysql_store_result(connection->getMySql()))
   {
      if (MYSQL_ROW row = mysql_fetch_row(result))
      {
         found = true;
         sync = atoi(notNull(row[0], "0"));
         applied = atol(notNull(row[1], "0"));
         lastState = notNull(row[2], "");
         dir = notNull(row[3], "");
      }

      mysql_free_result(result);
   }

   if (!found)
      return fail;

   if (dir.empty())
      dir = std::string(EPG2VDR_DATA_DIR) + "/channellogos";

   // version and logos have to fit together -> read both in one transaction

   std::vector<LogoFile> logos;
   bool complete {true};

   if (sync)
   {
      connection->startTransaction();
      getParameter("epgd", "channelLogoVersion", version);

      if (version > 0 && (version != applied || !isLogoDir(dir)))
      {
         std::vector<std::string> ids;

         channelLogoRelDb->clear();

         for (int f = selectLogos->find(); f && !stopping(); f = selectLogos->fetch())
            ids.push_back(notNull(channelLogoRelDb->getStrValue("CHANNELID"), ""));

         selectLogos->freeResult();

         for (const auto& id : ids)
         {
            channelLogoRelDb->clear();
            channelLogoRelDb->setValue("CHANNELID", id.c_str());

            if (stopping() || !channelLogoRelDb->find() || channelLogoRelDb->getValue("IMAGE")->isNull())
            {
               complete = false;
               break;
            }

            logos.push_back({ id, notNull(channelLogoRelDb->getStrValue("NAME"), ""), notNull(channelLogoRelDb->getStrValue("FORMAT"), ""),
                              std::string(channelLogoRelDb->getStrValue("IMAGE"), channelLogoRelDb->getValue("IMAGE")->getStrValueSize()) });

            channelLogoRelDb->reset();
         }
      }
      else
         version = 0;                     // nothing to do

      connection->commit();

      if (stopping() || !complete || !dbConnected())       // never write an incomplete list, the version stays pending
         return fail;
   }

   std::string state = lastState;
   int status {done};

   if (version > 0)
   {
      status = storeLogoFiles(dir, logos, state);

      if (status == success || state != lastState)
         tell(0, "Logos: Version %ld %s: %s", version, status == success ? "applied" : "NOT applied", state.c_str());
   }
   else if (state.empty())
      state = "ready=1";                  // tell the web frontend that we are able to write logos

   if (state == lastState && (version <= 0 || status != success))
      return status;

   // store the result, on failure keep the version -> retry with the next check

   state = connection->escapeSqlString(state.c_str());

   if (status == success && version > 0)
      connection->query("update vdrs set logover = %ld, logostate = '%s' where uuid = '%s'", version, state.c_str(), uuid.c_str());
   else
      connection->query("update vdrs set logostate = '%s' where uuid = '%s'", state.c_str(), uuid.c_str());

   return status;
}
