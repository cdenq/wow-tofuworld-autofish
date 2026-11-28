void AddSC_autofish_world();
void AddSC_tofu_auto_fishing();

// The core calls Add<deploy folder name, with "-" as "_">Scripts(), so the folder in WoW Projects\modules must stay mod-autofish.
void Addmod_autofishScripts()
{
    AddSC_autofish_world();
    AddSC_tofu_auto_fishing();
}
