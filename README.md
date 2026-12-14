# Aurora watch

When it's worth looking south for the aurora australis, on an M5Stack CoreS3. It reads NOAA's space weather data every few minutes and tells you, for where you are, whether to go outside tonight.

![The Now, Map and 3 days screens, from Sydney](docs/screens.png)

## What it does

- **Now** gives a verdict ("Look south now!", "Worth a look" or "Unlikely now") and what it's based on:
  - NOAA's aurora model: the highest chance of aurora within about 900 km south of you;
  - the Kp index now, against the Kp you'd need where you are;
  - the solar wind's speed and Bz (the direction of its magnetic field: below 0, south, lets the energy in);
  - whether it's dark, and when it gets dark if it isn't.
- **Map** shows NOAA's aurora forecast map of the southern hemisphere, cut to Australia and New Zealand's side. Green is a 10% chance or more.
- **3 days** graphs the Kp index, 3 hours a bar: grey for the last day, blue for NOAA's forecast, green for any bar that reaches the Kp you need. A yellow line marks that Kp.
- **Set** opens Setup. Back returns without changing anything.

A phone camera sees fainter aurora than your eyes, so "Worth a look" suggests one, facing south.

## How far south you need to be

The aurora sits in a ring round the south magnetic pole, and grows towards the equator as the Kp index rises. What counts is your geomagnetic latitude, measured from the magnetic pole, not the geographic one. The south magnetic pole is off Antarctica south of Australia, so Australia is closer to it than the map suggests: Hobart is about 50 S geomagnetic, Sydney about 40 S.

The board uses a rule of thumb: the aurora's edge is at about 66.5 - 2.05 Kp degrees geomagnetic, and you can see it low on the horizon from about 4.5 degrees further away. That gives roughly:

| Where | Geomagnetic latitude | Kp needed |
|---|---|---|
| Hobart | 50 S | 6 |
| Melbourne | 45 S | 8 |
| Sydney, Canberra, Adelaide, Perth | 40 to 43 S | 9 |

So from Sydney you need a big storm, like those of May and October 2024. From Tasmania or the south coast of Victoria it happens several times a year.

## Setup

The first time it starts, the board opens its own Wi-Fi network, `Aurora-Watch`. Scan the QR code on the screen or join it from your phone. Your phone shows the setup page as "Sign in to network". Fill in:

- your Wi-Fi;
- your rough latitude and longitude (2 decimal places is plenty; south is negative);
- your time zone.

Leave the location blank and the board guesses it from your internet address. Everything stays on the board.

If the board already knows a Wi-Fi network (from another app on the same Launcher), it joins it straight away and guesses the location.

## How it works

Everything comes from NOAA's [Space Weather Prediction Center](https://www.swpc.noaa.gov) (SWPC), which puts its data online as JSON:

- the estimated Kp index, updated each minute;
- the solar wind from the satellites at L1, 1.5 million km towards the Sun, about an hour ahead of the Earth;
- the 3-day Kp forecast;
- the [OVATION](https://www.swpc.noaa.gov/products/aurora-30-minute-forecast) aurora model: the chance of aurora for every degree of latitude and longitude, about 30 to 90 minutes ahead;
- the OVATION map of the southern hemisphere, an 800 x 800 JPEG, shown at half size.

The OVATION file covers the whole Earth and is about 900 KB, which takes the board most of a minute over HTTPS. It's in order of longitude, so the board asks for just the part near your longitude (an HTTP range request, about 140 KB), and falls back to the whole file if that part doesn't cover it.

Whether it's dark comes from the sun's height at your location: below 12 degrees under the horizon counts as dark.

The Kp and solar wind are fetched every 5 minutes, the model and map every 10, and the forecast every 3 hours. SWPC answers HTTP/1.1 requests in chunks, so the board asks in HTTP/1.0.

## The data

NOAA's data are in the public domain. NOAA asks for credit, and doesn't endorse this app. The screens say "Data: NOAA SWPC". This repository holds only code, apart from the screenshots above.

The verdict is a rule of thumb, not a forecast. The Bureau of Meteorology's [Space Weather Services](https://www.sws.bom.gov.au) issues aurora alerts and watches for Australia.

## Checking it

Over USB serial, `stats` prints the readings and the forecast, `fetch` fetches everything now, `shot` sends the screen (`python3 tools/screenshot.py /dev/cu.usbmodem1101 out.png`), and `tap X Y` touches it.

## Build

```bash
cd firmware
pio run -t upload
```

It is built to fit a 1.375 MB [Launcher](https://github.com/bmorcelli/Launcher) slot, and the build fails if it doesn't.

## Credits

- Data and map: [NOAA Space Weather Prediction Center](https://www.swpc.noaa.gov).
- Location guess: [ip-api.com](https://ip-api.com).
- Setup page: [WiFiManager](https://github.com/tzapu/WiFiManager).

## Licence

MIT
