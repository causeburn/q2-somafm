<p align="center"><img src="docs/banner-black.png" alt="soma fm, stamped UNOFFICIAL" width="800"></p>

# SomaFM for the Shanling Q2

> **This is an unofficial app.** It is a fan project, not made, endorsed or supported by SomaFM. SomaFM's
> name, station names and artwork belong to SomaFM. For trouble with the app, open an issue here rather
> than writing to SomaFM.

Every SomaFM station on a Shanling Q2 with [Q2 Pod](https://github.com/diamondBond/q2-pod): station
pictures, Cover Flow, song titles, favourites, On Now, genres, recent songs, a data saver and
listening stats. SomaFM is listener supported, so please
[support them](https://somafm.com/support/) if you enjoy it.

Created by [causeburn](https://github.com/causeburn), built with Claude.

## Install

Download `q2-somafm.zip` from [Releases](https://github.com/causeburn/q2-somafm/releases/latest), unzip it and copy the hidden `.somafm` folder to the card's top level. Eject
and unplug. SomaFM is in **Streaming**. It needs Wi-Fi and Q2 Pod 2.0.8 for everything here.

**Exit SomaFM**, last on the menu, stops the music and closes the app at once. Leaving with Return
stops it too, usually within 5 seconds (up to 20 from Now Playing, 2 minutes from Cover Flow). It plays
on while Now Playing is open and with the screen off. An older Q2 Pod that doesn't tell apps whether the
screen is on plays on after Return.

To update by hand, copy what is inside the zip's `.somafm` folder into `.q2/apps/somafm` on the card,
where Q2 Pod moves the app, and replace the old files. Favourites and settings stay.

Hold Play/Pause on a station to add it to Favourites or remove it. Prev and Next stay in the list
the station was started from.

## What it keeps and sends

`.somafm/userdata/` holds the options, favourites, hidden stations, stats, the station list and its
pictures. The app asks api.somafm.com for stations and songs, and SomaFM's servers for pictures and
sound. Stats never leave the card.

## Build

`make ROOTFS=dir` (see the Makefile) builds `dist/q2-somafm.zip`. `make check` runs the checks against a
made-up SomaFM. Based on [q2-radio](https://github.com/DiamondBond/q2-radio). GPL-3.0.
