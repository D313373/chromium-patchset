#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_SCRIPT_STORE_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_SCRIPT_STORE_H_

#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/values.h"

class Profile;

namespace dashboard {

// Set by the launcher for the headless listener child: the headed profile's
// SimulachromeData folder, so {Token} variables and secrets resolve the same
// in both processes.
inline constexpr char kSimulachromeDataDirEnv[] = "SIMULACHROME_DATA_DIR";

// <profile_path>/SimulachromeData, or the headed one inside the headless child.
base::FilePath SimulachromeDataDirFor(const base::FilePath& profile_path);

// Centralized script persistence utilities used by both Mojo and WebUI paths.
//
// Collection layout: Scripts/<collection>/<id>.json is addressed by the
// logical id "collection/id". A listener trigger may also use
// "collection:<name>" to mean every main script in that collection.
class ScriptStore {
 public:
  static constexpr char kCollectionRefPrefix[] = "collection:";

  // Returns the scripts directory for the given profile. Defaults to
  // <profile>/SimulachromeScripts, matching existing WebUI path logic.
  static base::FilePath ScriptsDir(Profile* profile);

  // Validates a logical script id (flat or "collection/basename").
  static bool IsValidScriptId(const std::string& id);

  // Validates a collection directory name.
  static bool IsValidCollectionName(const std::string& name);

  // True if |value| is a "collection:<name>" trigger reference.
  static bool IsCollectionRef(const std::string& value);

  // Returns the collection name from "collection:<name>", or empty.
  static std::string ParseCollectionRef(const std::string& value);

  // Formats "collection:<name>".
  static std::string FormatCollectionRef(const std::string& collection_name);

  // Collection segment of a script id, or empty for root scripts.
  static std::string CollectionOfScriptId(const std::string& id);

  // Absolute path for a logical script id under ScriptsDir.
  static base::FilePath PathForScriptId(Profile* profile, const std::string& id);

  // Reads a script JSON file into |out|. Returns true on success.
  static bool Read(Profile* profile, const std::string& id, base::Value::Dict* out);

  // Writes |in| as JSON for the given script id. Returns true on success.
  static bool Write(Profile* profile, const std::string& id, const base::Value::Dict& in);

  // Deletes the script JSON file for the given script id. Returns true if the
  // file was removed or did not exist.
  static bool Delete(Profile* profile, const std::string& id);

  // Ensures an empty collection subdirectory exists.
  static bool EnsureCollection(Profile* profile, const std::string& collection_name);

  // Lists collection directory names (non-recursive children of ScriptsDir).
  static std::vector<std::string> ListCollections(Profile* profile);

  // Loads all scripts { id -> Dict } from disk (root + one-level collections).
  static base::Value::Dict LoadAll(Profile* profile);
};

}  // namespace dashboard

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_SCRIPT_STORE_H_
