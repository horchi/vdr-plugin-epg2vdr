/*
 * logofiles.h: EPG2VDR plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 */

#ifndef __LOGOFILES_H
#define __LOGOFILES_H

#include <string>
#include <vector>

//***************************************************************************
// Logo Files
//  - write the channel logos to the directory used by the skins
//***************************************************************************

struct LogoFile
{
   std::string id;          // channel id
   std::string name;        // channel name
   std::string format;      // svg, png
   std::string image;
};

// true if the directory was written by storeLogoFiles()

bool isLogoDir(const std::string& dir);

// write the logos and delete the vanished ones, state is the result for the web frontend

int storeLogoFiles(const std::string& dir, const std::vector<LogoFile>& logos, std::string& state);

#endif // __LOGOFILES_H
