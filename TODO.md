# Rendering

- [ ] Carry material colour into off-screen ray hits for diffuse indirect lighting.
- [ ] Prototype ray-traced reflections on opaque glossy surfaces.
- [ ] Identify local light sources and trace their shadows in the lighting pass.
- [ ] Fix the known graphics bugs.
- [ ] View distance for screen ratios other than 16:9: an option, or applied automatically.
- [ ] Path tracing, or other graphics enhancements.
- [ ] Measure what causes the stutters in new places; if it is texture uploads, try host image copy (optional, Vulkan 1.3 stays
  the minimum).

# Interface

- [x] New app icon for the launcher and the game executable.
- [ ] Launcher option to skip the intro videos.
- [ ] Save file management: back up, restore, import and delete saves.
- [ ] Touch-only and mouse-only support: play the whole game without a controller or keyboard.
- [ ] Translations of the in-game texts into more languages.
- [ ] Better looking performance overlay, with customisation.
- [ ] Put the F1 options directly into the game's own menu.
- [ ] Better UI/UX of the options.

# Input

- [ ] Rumble and haptic feedback.

# Project

- [ ] Simpler folder structure, with folder and file names that reflect TacticBunnies rather than other games.
- [x] Installation for new users: one zip, the launcher asks for the game and builds it. Next: saves outside `build/`.
- [x] Updates from GitHub: the launcher looks for a newer release and installs it.
- [ ] Read the game data straight from the XCI, NSP or folder instead of copying it, to save 3 GB.
- [ ] Other features.
