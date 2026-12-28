Lumina Portable
===============

Extract the entire Lumina folder and run Lumina.exe. Keep portable.flag
beside the executable. The viewer includes the x64 Visual C++ runtime
files it needs. No administrator access is required to view photos.

To open a photo, drop it (or a folder) on the Lumina window or on
Lumina.exe, or press Ctrl+O. You do not need to change your default
photo app.

Preferences and window placement are stored in data\settings.ini.
The location cache in data\location_cache.txt may contain private
locations. Do not share the data folder. On read-only media changes
last only for the current session.

Close Lumina before updating. Extract the new ZIP and copy your data
folder into the new Lumina folder. Older releases used the installed
app's registry preferences. These are left untouched and are not imported.

Explorer thumbnails (optional)
------------------------------
For Explorer integration we recommend the installer. The optional
extras\LuminaShell.dll registers system-wide and may require the x64
Visual C++ Redistributable. Skip this step if Lumina is already installed.
Only register from a permanent, trusted location. In an elevated command
prompt, replace the example path with your actual path.

Register:
  regsvr32 "C:\Tools\Lumina\extras\LuminaShell.dll"

Unregister before moving or removing the folder:
  regsvr32 /u "C:\Tools\Lumina\extras\LuminaShell.dll"

If you chose Lumina as a default app, change the association in Windows
Settings before removing it. Otherwise simply delete the portable folder.
https://github.com/aykq/Lumina
