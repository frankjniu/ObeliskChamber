Obelisk Chamber @VERSION@, native Linux version (beta), x86-64

Extract the whole tar into a new, writable folder on a filesystem that can run
programs. Keep tools/ beside ObeliskChamber-launcher.AppImage. Do not unpack
this archive over a Windows, Proton or earlier Linux installation.

Run ./ObeliskChamber-launcher.AppImage in Desktop Mode.
If the launcher or a shortcut you made won't start, put --appimage-extract-and-run right after the AppImage name, before --play or any other options.
Choose your own decrypted game files (.nup or a dump folder) and update, then
press Set up. Keep a folder dump where you selected it. The first build takes
time and disk space. It uses the bundled Linux tools to produce ObeliskChamber
on this PC. Press Play. A Vulkan 1.3 driver is required.

With Build processes set to 0, Set up uses one process per 2 GiB of available
memory, up to one fewer than your CPU threads and always at least one.
Choose a positive number in Settings to set your own limit.

Add to Steam creates a separate Linux shortcut. Leave compatibility tools off.
If /tmp doesn't allow programs to run, put TMPDIR=/path/to/a/writable/folder before %command% in Steam's launch options.
The shortcut uses the launcher with --play. Run Set up in Desktop Mode again
after changing game updates or code patches. For unattended setup, run the
same AppImage with --prepare --game "/path/to/your dump" before using --play.

Use file mods in mods for 1.2.0 or mods-131072 for the earlier update. If a mod
contains a Windows DLL, move the whole mod out of this folder and keep using it
with the Proton package. Removing just its DLL can break its data or patches.
Set up and Play stop while a Windows DLL is anywhere in the mods folder, even
if the mod is switched off.
Trinity Core and Windows graphics plug-ins are not included.

Updates and saves

Keep the old installation. Unpack each beta alongside it and test a fresh
build first. For either direction, close both games and back up the saves
before importing. Set up the SAME game update and account in the destination.
On the Play page, under Saves, press Import saves and choose the source's save
folder for 1.2.0 or save-131072 for the older update. Import replaces the
destination after making a safety copy. Check that progress loads before
removing anything. To return, open the old launcher and repeat the import in
reverse if you need the newer progress.
Saves do not sync automatically. Do not point both packages at one live save.
A native game locks its save base while running. The Windows game under Proton
cannot see this lock, whatever its version. If the log warns it could not lock
the folder, run only one copy.
