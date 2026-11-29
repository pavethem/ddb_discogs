# Discogs Tagger for DeaDBeeF

Tags local files with release data from [Discogs](https://www.discogs.com), inspired by foobar2000's foo_discogger.
GTK3 UI only.

## Build and install

Needs the DeaDBeeF headers, gtk3, jansson and libcurl.

On Arch Linux:

```
sudo pacman -S --needed base-devel gtk3 jansson curl
```

DeaDBeeF includes the required headers.

Then:

```
make
make install      # installs to ~/.local/lib/deadbeef/ddb_discogs.so
```

Restart DeaDBeeF afterwards.

## Setup

Discogs requires authentication for searching. Create a personal access token at
https://www.discogs.com/settings/developers and paste it into
Preferences > Plugins > Discogs Tagger > Configure.

## Usage

1. Select the tracks of one album in the playlist, right-click them and choose **Tag with Discogs…**.
2. The search box is prefilled with the album artist and album, and the search runs right away.
   You can also type a Discogs release URL, `r12345`, or a release ID.
   If the files already have a `DISCOGS_RELEASE_ID` tag, that release is loaded directly.
3. Select a release. Its tracklist is shown next to your files, with both lengths, so you can check the match.
4. If files are in the wrong order, or the release has extra tracks (videos, bonus tracks you don't have),
   use **File Up** / **File Down** to move files to the right Discogs track.
5. Click **Write Tags**.

## Written tags

`TITLE`, `ARTIST`, `ALBUM ARTIST`, `ALBUM`, `TRACKNUMBER`/`TOTALTRACKS`, `DISCNUMBER`/`TOTALDISCS`
(only for multi-disc releases, otherwise removed), `DATE` (year, or the full release date), `GENRE` (genres, styles or
both).

With "Write label, catalog number, …" enabled (default): `LABEL`, `CATALOGNUMBER`, `COUNTRY`, `MEDIA`,
`DISCOGS_RELEASE_ID`, `DISCOGS_MASTER_ID`.

Track numbers count from 1 on each disc. Vinyl side positions (`A1`, `B2`) become 1, 2, 3, … Discogs artist
disambiguation suffixes like `Nirvana (2)` are removed.

This plugin uses the Discogs API but is not affiliated with, sponsored or endorsed by Discogs.
