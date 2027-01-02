/*
 * logofiles.c: EPG2VDR plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "lib/common.h"
#include "logofiles.h"

// list of the files written by us, other files are never changed or deleted

static const char* const listName {".epg2vdr-logos"};

//***************************************************************************
// Tools
//***************************************************************************

// only ASCII, like the skins do it

static std::string lower(std::string s)
{
   for (auto& c : s)
   {
      if (c >= 'A' && c <= 'Z')
         c += 'a' - 'A';
   }

   return s;
}

// usable as file name, not hidden and without path

static bool isFileName(const std::string& name)
{
   if (name.empty() || name.size() > 200 || name[0] == '.')
      return false;

   for (unsigned char c : name)
   {
      if (c == '/' || c < ' ')
         return false;
   }

   return true;
}

static bool exists(const std::string& path)
{
   struct stat fs;

   return lstat(path.c_str(), &fs) == 0;
}

static bool isEmptyDir(const std::string& dir)
{
   DIR* d = opendir(dir.c_str());
   bool empty {true};

   if (!d)
      return false;

   while (struct dirent* e = readdir(d))
   {
      if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
         empty = false;
   }

   closedir(d);

   return empty;
}

static int makeDirs(const std::string& dir)
{
   struct stat fs;

   for (size_t p = dir.find('/', 1); ; p = dir.find('/', p + 1))
   {
      const std::string part = dir.substr(0, p);

      if (stat(part.c_str(), &fs) != 0 && mkdir(part.c_str(), 0755) != 0 && errno != EEXIST)
         return fail;

      if (p == std::string::npos)
         break;
   }

   return stat(dir.c_str(), &fs) == 0 && S_ISDIR(fs.st_mode) ? success : fail;
}

static std::string readFile(const std::string& path)
{
   std::ifstream in(path.c_str(), std::ios::binary);
   std::stringstream s;

   s << in.rdbuf();

   return s.str();
}

// complete or not at all, the skins may read it at the same time

static int writeFile(const std::string& dir, const std::string& name, const std::string& data)
{
   const std::string tmp = dir + "/" + listName + ".tmp";

   {
      std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);

      out.write(data.data(), data.size());
      out.close();

      if (!out)
      {
         unlink(tmp.c_str());
         return fail;
      }
   }

   chmod(tmp.c_str(), 0644);

   if (rename(tmp.c_str(), (dir + "/" + name).c_str()) != 0)
   {
      unlink(tmp.c_str());
      return fail;
   }

   return success;
}

static int writeLink(const std::string& path, const std::string& target)
{
   char buf[PATH_MAX];
   ssize_t size = readlink(path.c_str(), buf, sizeof(buf));

   if (size > 0 && std::string(buf, size) == target)
      return done;

   unlink(path.c_str());

   return symlink(target.c_str(), path.c_str()) == 0 ? success : fail;
}

static int writeList(const std::string& dir, const std::set<std::string>& files)
{
   std::string data;

   for (const auto& f : files)
      data += f + "\n";

   return writeFile(dir, listName, data);
}

bool isLogoDir(const std::string& dir)
{
   return exists(dir + "/" + listName);
}

//***************************************************************************
// Store Logo Files
//  - <channel id in lower case>.<format> is the logo, the channel id and the name in
//     lower case are links to it: skindesigner looks for both in lower case, osd2web
//     for the name or (option -i) the channel id
//***************************************************************************

int storeLogoFiles(const std::string& path, const std::vector<LogoFile>& logos, std::string& state)
{
   std::string dir = path;

   while (dir.size() > 1 && dir[dir.size()-1] == '/')
      dir.erase(dir.size()-1);

   const std::string where = " dir=" + dir;

   if (dir.size() < 2 || dir[0] != '/' || (dir + "/").find("/../") != std::string::npos)
   {
      state = "error=path" + where;
      return fail;
   }

   if (logos.empty())                     // never delete all
   {
      state = "error=empty" + where;
      return fail;
   }

   if (makeDirs(dir) != success)
   {
      tell(0, "Logos: Can't create directory '%s', %s", dir.c_str(), strerror(errno));
      state = "error=write" + where;
      return fail;
   }

   if (!isLogoDir(dir) && !isEmptyDir(dir))
   {
      tell(0, "Logos: Directory '%s' contains other files, nothing written", dir.c_str());
      state = "error=foreign" + where;
      return fail;
   }

   // files of the last run

   std::set<std::string> known;
   std::istringstream list(readFile(dir + "/" + listName));

   for (std::string line; std::getline(list, line); )
   {
      if (isFileName(line))
         known.insert(line);
   }

   // wanted files, the first one wins if two channels have the same name

   std::map<std::string,const LogoFile*> files;
   std::map<std::string,std::string> links;

   for (const auto& l : logos)
   {
      if (isFileName(l.id) && (l.format == "svg" || l.format == "png"))
         files[lower(l.id) + "." + l.format] = &l;
   }

   for (const auto& l : logos)
   {
      const std::string file = lower(l.id) + "." + l.format;

      if (!files.count(file))
         continue;

      for (const auto& name : { l.id, lower(l.name) })
      {
         const std::string link = name + "." + l.format;

         if (isFileName(name) && !files.count(link) && !links.count(link))
            links[link] = file;
      }
   }

   // at first the list, to know our files even if we are interrupted

   std::set<std::string> ours;
   std::set<std::string> all = known;
   int kept {0};

   auto mine = [&](const std::string& name)
   {
      if (!known.count(name) && exists(dir + "/" + name))
      {
         kept++;                          // file of the user
         return false;
      }

      ours.insert(name);
      all.insert(name);
      return true;
   };

   for (auto it = files.begin(); it != files.end(); )
      it = mine(it->first) ? std::next(it) : files.erase(it);

   for (auto it = links.begin(); it != links.end(); )
      it = mine(it->first) ? std::next(it) : links.erase(it);

   int status = writeList(dir, all);
   int written {0};
   int deleted {0};

   for (auto it = files.begin(); it != files.end() && status == success; ++it)
   {
      if (exists(dir + "/" + it->first) && readFile(dir + "/" + it->first) == it->second->image)
         continue;

      status = writeFile(dir, it->first, it->second->image);
      written++;
   }

   for (auto it = links.begin(); it != links.end() && status == success; ++it)
   {
      if (writeLink(dir + "/" + it->first, it->second) == fail)
         status = fail;
   }

   if (status == success)
   {
      for (const auto& name : known)
      {
         if (!ours.count(name) && unlink((dir + "/" + name).c_str()) == 0)
            deleted++;
      }

      status = writeList(dir, ours);
   }

   if (status != success)
   {
      tell(0, "Logos: Writing to '%s' failed, %s", dir.c_str(), strerror(errno));
      state = "error=write" + where;
      return fail;
   }

   state = "files=" + std::to_string(files.size()) + " written=" + std::to_string(written) + " deleted=" + std::to_string(deleted)
      + " kept=" + std::to_string(kept) + where;

   return success;
}
