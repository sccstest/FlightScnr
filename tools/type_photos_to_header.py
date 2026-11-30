#!/usr/bin/env python3
"""Build the ICAO type designator -> Wikipedia type photo table (run by hand).

When no photo of the exact airframe exists, the flight detail page shows a photo of
the aircraft TYPE from its English Wikipedia article ("Type photo - Wikipedia"). The
device used to search Wikipedia at run time, which sometimes picked the wrong page
(the Beech 23 "Sundowner" came back as a boat). This tool does the matching offline
and checks every match, so the device only looks the type up in a flash table and
fetches one image.

For every ICAO type designator in tar1090-db (the same list as
tools/icao_types_to_header.py) it finds the article:
  1. CURATED below (hand-checked; the commonest GA types and the ones search gets
     wrong), else
  2. the "List of aircraft type designators" article (ICAO code -> linked model), else
  3. a Wikipedia search on the tar1090 type name, accepted only when the article title
     (or the redirect that matched) contains the model number or name.
Every article must be a plain page (not a disambiguation page) whose short description
says it is an aircraft, and its photo must be a JPEG photo in landscape shape whose
file name doesn't say drawing / diagram / logo / cockpit etc. (no SVGs or 3-views).
When the lead image fails, the article's other JPEGs that name the model are tried.

Outputs (committed; the build does not regenerate them):
  include/data/type_photos.h, src/data/type_photos.cpp  - the flash table
  tools/type_photos.csv                                  - the mapping, for review

The table stores the Wikimedia file path ("commons/a/ae/Name.jpg"); the device asks
for the standard 330 px thumbnail of it ("+" prefix) or the file itself when the
original is smaller ("=" prefix), straight from upload.wikimedia.org (Wikimedia
rate-limits the images.weserv.nl proxy; its thumbnails are baseline JPEGs that fit
the photo box). No Wikipedia API call is made on the device.

The mapping was reviewed by hand for the commonest types (CURATED); a search match
must also name the type's maker in its title or description (MAKER_GROUPS), and a
bare model number needs 3+ digits (an "AT-301/401" landed on the "LN.401", an "M-26"
on the "C-26").

Usage:  python tools/type_photos_to_header.py            (uses tools/.cache/)
        python tools/type_photos_to_header.py --refresh  (re-query Wikipedia)
"""

from __future__ import annotations

import argparse
import csv
import gzip
import json
import re
import sys
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
from collections import Counter, defaultdict
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
sys.path.insert(0, str(TOOLS))
import icao_types_to_header as icao  # noqa: E402

UA = "FlightScnr-tools/1.0 (type photo table; +https://github.com/yashmulgaonkar/FlightScnr)"
API = "https://en.wikipedia.org/w/api.php"
CACHE = TOOLS / ".cache" / "type_photos"
# Wikimedia thumbnail width. 330 px is the size page previews and the REST summary use,
# so it is already rendered and cached for every lead image; other widths (500 ...)
# may have to be rendered on request, which Wikimedia rate-limits. 330 px fits the 4C's
# 360 x 240 photo box as is (the S3 boards decode it at half size).
THUMB_W = 330

# Hand-checked article titles. Also where search fails or picks a sibling model.
CURATED: dict[str, str] = {
    "C172": "Cessna 172", "P28A": "Piper PA-28 Cherokee", "C182": "Cessna 182 Skylane",
    "C150": "Cessna 150", "M20P": "Mooney M20", "M20T": "Mooney M20", "BE35": "Beechcraft Bonanza",
    "BE33": "Beechcraft Bonanza", "BE36": "Beechcraft Bonanza", "SR22": "Cirrus SR22",
    "S22T": "Cirrus SR22", "SR20": "Cirrus SR20", "PA18": "Piper PA-18 Super Cub",
    "J3": "Piper J-3 Cub", "R44": "Robinson R44", "R22": "Robinson R22", "R66": "Robinson R66",
    "CH7A": "Bellanca Champion", "CH7B": "Bellanca Citabria", "P28R": "Piper PA-28R Cherokee Arrow",
    "P28B": "Piper PA-28 Cherokee", "P28T": "Piper PA-28R Cherokee Arrow",
    "PA22": "Piper PA-22 Tri-Pacer", "B06": "Bell 206", "B06T": "Bell 206",
    "AS50": "Eurocopter AS350 Écureuil", "C152": "Cessna 152", "C180": "Cessna 180 Skywagon",
    "PA24": "Piper PA-24 Comanche", "C208": "Cessna 208 Caravan", "T206": "Cessna 206",
    "C206": "Cessna 206", "PC12": "Pilatus PC-12", "BE20": "Beechcraft Super King Air",
    "RV6": "Van's Aircraft RV-6", "RV7": "Van's Aircraft RV-7", "RV8": "Van's Aircraft RV-8",
    "RV4": "Van's Aircraft RV-4", "RV9": "Van's Aircraft RV-9", "RV10": "Van's Aircraft RV-10",
    "RV12": "Van's Aircraft RV-12", "RV14": "Van's Aircraft RV-14", "PA32": "Piper PA-32",
    "C170": "Cessna 170", "AA5": "Grumman American AA-5", "AA1": "American Aviation AA-1",
    "P32R": "Piper PA-32R", "DA40": "Diamond DA40 Diamond Star", "DA42": "Diamond DA42 Twin Star",
    "DA62": "Diamond DA62", "DA20": "Diamond DA20", "C210": "Cessna 210 Centurion",
    "P210": "Cessna 210 Centurion", "C185": "Cessna 185 Skywagon", "C140": "Cessna 140",
    "C310": "Cessna 310", "ST75": "Boeing-Stearman Model 75", "BE58": "Beechcraft Baron",
    "BE55": "Beechcraft Baron", "BE95": "Beechcraft Travel Air", "PA34": "Piper PA-34 Seneca",
    "ERCO": "ERCO Ercoupe", "L8": "Luscombe 8", "EC45": "Eurocopter EC145",
    "TAYB": "Taylorcraft B", "BE23": "Beechcraft Musketeer", "BE19": "Beechcraft Musketeer",
    "BE24": "Beechcraft Musketeer", "BE76": "Beechcraft Duchess", "BE9L": "Beechcraft King Air",
    "BE9T": "Beechcraft King Air", "BE10": "Beechcraft King Air", "B350": "Beechcraft Super King Air",
    "BE30": "Beechcraft Super King Air", "BE40": "Beechcraft Premier I",
    "PA44": "Piper PA-44 Seminole", "PA46": "Piper PA-46", "PA31": "Piper PA-31 Navajo",
    "PA30": "Piper PA-30 Twin Comanche", "PA23": "Piper PA-23", "PA20": "Piper PA-20 Pacer",
    "PA25": "Piper PA-25 Pawnee", "PA12": "Piper PA-12 Super Cruiser", "PA11": "Piper J-3 Cub",
    "PA38": "Piper PA-38 Tomahawk", "P46T": "Piper PA-46", "PA27": "Piper PA-23",
    "PA36": "Piper PA-36 Pawnee Brave", "C177": "Cessna 177 Cardinal", "C195": "Cessna 195",
    "C120": "Cessna 120", "C162": "Cessna 162 Skycatcher", "C175": "Cessna 175 Skylark",
    "C188": "Cessna 188", "C205": "Cessna 205", "C207": "Cessna 207", "C303": "Cessna 303",
    "C337": "Cessna Skymaster", "C340": "Cessna 340", "C402": "Cessna 402", "C404": "Cessna 404 Titan",
    "C414": "Cessna 414", "C421": "Cessna 421", "C425": "Cessna 425", "C441": "Cessna 441 Conquest II",
    "C72R": "Cessna 172", "C77R": "Cessna 177 Cardinal", "C82R": "Cessna 182 Skylane",
    "C25A": "Cessna CitationJet/M2", "C25B": "Cessna CitationJet/M2", "C25C": "Cessna CitationJet/M2",
    "C25M": "Cessna CitationJet/M2", "C500": "Cessna Citation I", "C501": "Cessna Citation I",
    "C510": "Cessna Citation Mustang", "C525": "Cessna CitationJet/M2", "C550": "Cessna Citation II",
    "C551": "Cessna Citation II", "C560": "Cessna Citation V", "C56X": "Cessna Citation Excel",
    "C650": "Cessna Citation III", "C680": "Cessna Citation Sovereign",
    "C68A": "Cessna Citation Latitude", "C700": "Cessna Citation Longitude",
    "C750": "Cessna Citation X", "E50P": "Embraer Phenom 100", "E55P": "Embraer Phenom 300",
    "E545": "Embraer Legacy 450/500 and Praetor 500/600", "E550": "Embraer Legacy 450/500 and Praetor 500/600",
    "E135": "Embraer ERJ family", "E145": "Embraer ERJ family", "E35L": "Embraer Legacy 600",
    "SF50": "Cirrus Vision SF50", "PC24": "Pilatus PC-24", "PC6T": "Pilatus PC-6 Porter",
    "PC7": "Pilatus PC-7", "PC9": "Pilatus PC-9", "PC21": "Pilatus PC-21",
    "TBM7": "SOCATA TBM", "TBM8": "SOCATA TBM", "TBM9": "SOCATA TBM",
    "CL30": "Bombardier Challenger 300", "CL35": "Bombardier Challenger 300",
    "CL60": "Bombardier Challenger 600 series", "GLEX": "Bombardier Global Express",
    "GL5T": "Bombardier Global Express", "GL7T": "Bombardier Global 7500",
    "GLF4": "Gulfstream IV", "GLF5": "Gulfstream V", "GLF6": "Gulfstream G650",
    "GA5C": "Gulfstream G500/G600", "GA6C": "Gulfstream G500/G600", "G280": "Gulfstream G280",
    "GALX": "IAI Galaxy", "ASTR": "IAI Astra", "LJ35": "Learjet 35", "LJ31": "Learjet 31",
    "LJ45": "Learjet 45", "LJ40": "Learjet 45", "LJ60": "Learjet 60", "LJ75": "Learjet 45",
    "H25B": "Hawker 800", "H25C": "Hawker 800", "HA4T": "Hawker 4000", "HDJT": "Honda HA-420 HondaJet",
    "FA50": "Dassault Falcon 50", "FA7X": "Dassault Falcon 7X", "FA8X": "Dassault Falcon 8X",
    "F900": "Dassault Falcon 900", "F2TH": "Dassault Falcon 2000", "FA20": "Dassault Falcon 20",
    "FA10": "Dassault Falcon 10", "FA6X": "Dassault Falcon 6X", "PRM1": "Beechcraft Premier I",
    "BE18": "Beechcraft Model 18", "BE17": "Beechcraft Model 17 Staggerwing",
    "BE50": "Beechcraft Twin Bonanza", "BE60": "Beechcraft Duke", "BE65": "Beechcraft Queen Air",
    "BE80": "Beechcraft Queen Air", "BE99": "Beechcraft Model 99", "BE77": "Beechcraft Skipper",
"B190": "Beechcraft 1900", "T34P": "Beechcraft T-34 Mentor",
    "T6": "North American T-6 Texan", "TEX2": "Beechcraft T-6 Texan II", "P51": "North American P-51 Mustang",
    "AC11": "Rockwell Commander 112", "AC50": "Aero Commander 500", "AC68": "Aero Commander 500",
    "AC90": "Aero Commander 680", "AC95": "Aero Commander 680", "AEST": "Piper PA-60 Aerostar",
    "NAVI": "Ryan Navion", "GC1": "Globe Swift", "LA4": "Lake LA-4", "SIRA": "SIAI-Marchetti S.205",
    "COL3": "Columbia 350", "COL4": "Cessna 400", "LNC4": "Cessna 400", "LNC2": "Lancair 320",
    "EVOT": "Lancair Evolution", "GLST": "Glasair GlaStar",
    "KODI": "Kodiak 100", "QUES": "Kodiak 100", "EPIC": "Epic LT", "GA8": "GippsAero GA8 Airvan",
    "M7": "Maule M-7", "M5": "Maule M-5", "M4": "Maule M-4", "M6": "Maule M-6",
    "CUB": "Piper J-3 Cub", "ACUB": "American Champion Scout", "SCUB": "CubCrafters Carbon Cub",
    "CRUZ": "CZAW SportCruiser", "SKRA": "Flight Design CT", "CTSW": "Flight Design CT",
    "TECN": "Tecnam P2002 Sierra", "P92": "Tecnam P92", "SLG2": "Remos GX",
    "AT3T": "Air Tractor AT-302", "AT5T": "Air Tractor AT-502", "AT6T": "Air Tractor AT-602",
    "AT8T": "Air Tractor AT-802", "AT4T": "Air Tractor AT-400",
    "S2P": "Pitts Special", "PTS1": "Pitts Special", "PTS2": "Pitts Special",
    "EXTR": "Extra EA-300", "E300": "Extra EA-300", "CAP2": "Mudry CAP 10",
    "DHC2": "de Havilland Canada DHC-2 Beaver", "DHC3": "de Havilland Canada DHC-3 Otter",
    "DH3T": "de Havilland Canada DHC-3 Otter", "DHC6": "de Havilland Canada DHC-6 Twin Otter",
    "DHC7": "de Havilland Canada Dash 7", "DH8A": "De Havilland Canada Dash 8",
    "DH8B": "De Havilland Canada Dash 8", "DH8C": "De Havilland Canada Dash 8",
    "DH8D": "De Havilland Canada Dash 8", "DHC1": "de Havilland Canada DHC-1 Chipmunk",
    "B407": "Bell 407", "B429": "Bell 429 GlobalRanger", "B412": "Bell 412", "B212": "Bell 212",
    "B505": "Bell 505 Jet Ranger X", "B427": "Bell 427", "B430": "Bell 430", "B222": "Bell 222",
    "B47G": "Bell 47", "UH1": "Bell UH-1 Iroquois", "UH1Y": "Bell UH-1Y Venom",
    "H500": "MD Helicopters MD 500", "H269": "Schweizer S300", "S300": "Schweizer S300",
    "EN28": "Enstrom F-28", "EN48": "Enstrom 480", "EC20": "Eurocopter EC120 Colibri",
    "EC30": "Airbus Helicopters H130", "EC35": "Eurocopter EC135", "EC55": "Eurocopter EC155",
    "EC75": "Airbus Helicopters H175", "EC25": "Eurocopter EC225 Super Puma",
    "AS55": "Eurocopter AS355 Écureuil 2", "AS65": "Eurocopter AS365 Dauphin",
    "AS32": "Eurocopter AS332 Super Puma", "A109": "AgustaWestland AW109", "A119": "AgustaWestland AW119 Koala",
    "A139": "AgustaWestland AW139", "A169": "AgustaWestland AW169", "A189": "AgustaWestland AW189",
    "S76": "Sikorsky S-76", "S92": "Sikorsky S-92", "H60": "Sikorsky UH-60 Black Hawk",
    "S70": "Sikorsky UH-60 Black Hawk", "H47": "Boeing CH-47 Chinook", "H53": "Sikorsky CH-53E Super Stallion",
    "H53S": "Sikorsky CH-53E Super Stallion", "V22": "Bell Boeing V-22 Osprey", "MD52": "MD Helicopters MD 520N",
    "MD60": "MD Helicopters MD 600N", "EXPL": "MD Helicopters MD Explorer", "H64": "Boeing AH-64 Apache",
    "BK17": "Eurocopter EC145", "B105": "MBB Bo 105", "GAZL": "Aérospatiale Gazelle",
    "ALO3": "Aérospatiale Alouette III", "A149": "AgustaWestland AW149", "CABR": "Guimbal Cabri G2",
    "C130": "Lockheed C-130 Hercules", "C30J": "Lockheed Martin C-130J Super Hercules",
    "C17": "Boeing C-17 Globemaster III", "C5M": "Lockheed C-5 Galaxy", "C5": "Lockheed C-5 Galaxy",
    "K35R": "Boeing KC-135 Stratotanker", "KC46": "Boeing KC-46 Pegasus", "E3TF": "Boeing E-3 Sentry",
    "P8": "Boeing P-8 Poseidon", "P3": "Lockheed P-3 Orion", "B52": "Boeing B-52 Stratofortress",
    "F16": "General Dynamics F-16 Fighting Falcon", "F15": "McDonnell Douglas F-15 Eagle",
    "F18H": "Boeing F/A-18E/F Super Hornet", "F18S": "Boeing F/A-18E/F Super Hornet",
    "F35": "Lockheed Martin F-35 Lightning II", "F22": "Lockheed Martin F-22 Raptor",
    "A10": "Fairchild Republic A-10 Thunderbolt II", "T38": "Northrop T-38 Talon",
    "C12": "Beechcraft C-12 Huron", "C2": "Grumman C-2 Greyhound", "E2": "Northrop Grumman E-2 Hawkeye",
    "U2": "Lockheed U-2", "C560": "Cessna Citation V", "C26": "Fairchild Swearingen Metroliner",
    "SW4": "Fairchild Swearingen Metroliner", "SW3": "Fairchild Swearingen Metroliner",
    "D328": "Dornier 328", "J328": "Fairchild Dornier 328JET", "SB20": "Saab 2000", "SF34": "Saab 340",
    "AT72": "ATR 72", "AT75": "ATR 72", "AT76": "ATR 72", "AT43": "ATR 42", "AT45": "ATR 42",
    "AT46": "ATR 42", "CRJ2": "Bombardier CRJ100/200", "CRJ1": "Bombardier CRJ100/200",
    "CRJ7": "Bombardier CRJ700 series", "CRJ9": "Bombardier CRJ700 series", "CRJX": "Bombardier CRJ700 series",
    "E170": "Embraer E-Jet family", "E75L": "Embraer E-Jet family", "E75S": "Embraer E-Jet family",
    "E190": "Embraer E-Jet family", "E195": "Embraer E-Jet family", "E290": "Embraer E-Jet E2 family",
    "E295": "Embraer E-Jet E2 family", "BCS1": "Airbus A220", "BCS3": "Airbus A220",
    "A318": "Airbus A318", "A319": "Airbus A319", "A320": "Airbus A320 family", "A321": "Airbus A321",
    "A19N": "Airbus A320neo family", "A20N": "Airbus A320neo family", "A21N": "Airbus A321neo",
    "A332": "Airbus A330", "A333": "Airbus A330", "A338": "Airbus A330neo", "A339": "Airbus A330neo",
    "A359": "Airbus A350", "A35K": "Airbus A350", "A388": "Airbus A380", "A306": "Airbus A300",
    "A310": "Airbus A310", "A343": "Airbus A340", "A346": "Airbus A340",
    "B712": "Boeing 717", "B732": "Boeing 737 Original", "B733": "Boeing 737 Classic",
    "B734": "Boeing 737 Classic", "B735": "Boeing 737 Classic", "B736": "Boeing 737 Next Generation",
    "B737": "Boeing 737 Next Generation", "B738": "Boeing 737 Next Generation",
    "B739": "Boeing 737 Next Generation", "B37M": "Boeing 737 MAX", "B38M": "Boeing 737 MAX",
    "B39M": "Boeing 737 MAX", "B3XM": "Boeing 737 MAX", "B752": "Boeing 757", "B753": "Boeing 757",
    "B762": "Boeing 767", "B763": "Boeing 767", "B764": "Boeing 767", "B772": "Boeing 777",
    "B773": "Boeing 777", "B77L": "Boeing 777", "B77W": "Boeing 777", "B778": "Boeing 777X",
    "B779": "Boeing 777X", "B788": "Boeing 787 Dreamliner", "B789": "Boeing 787 Dreamliner",
    "B78X": "Boeing 787 Dreamliner", "B744": "Boeing 747-400", "B748": "Boeing 747-8",
    "B742": "Boeing 747", "MD11": "McDonnell Douglas MD-11", "MD82": "McDonnell Douglas MD-80",
    "MD83": "McDonnell Douglas MD-80", "MD88": "McDonnell Douglas MD-80", "MD90": "McDonnell Douglas MD-90",
    "DC10": "McDonnell Douglas DC-10", "DC93": "McDonnell Douglas DC-9", "DC3": "Douglas DC-3",
    "DC6": "Douglas DC-6", "B190": "Beechcraft 1900", "JS31": "British Aerospace Jetstream",
    "JS32": "British Aerospace Jetstream", "JS41": "British Aerospace Jetstream 41",
    "B461": "British Aerospace 146", "RJ85": "Avro RJ85", "F100": "Fokker 100", "F70": "Fokker 70",
    "F50": "Fokker 50", "CN35": "CASA/IPTN CN-235", "C295": "Airbus C-295", "AN26": "Antonov An-26",
    "AN12": "Antonov An-12", "A400": "Airbus A400M Atlas", "B1": "Rockwell B-1 Lancer",
    "C82S": "Cessna 182 Skylane", "C82T": "Cessna 182 Skylane", "T210": "Cessna 210 Centurion",
    "P208": "Tecnam P2008", "TB20": "SOCATA TB", "TB21": "SOCATA TB", "TB10": "SOCATA TB",
    "TOBA": "SOCATA TB", "TAMP": "SOCATA TB", "O1": "Cessna O-1 Bird Dog", "SS2T": "Ayres Thrush",
    "P28U": "Piper PA-28R Cherokee Arrow", "P28S": "Piper PA-28R Cherokee Arrow",
    "P32T": "Piper PA-32R", "PAY1": "Piper PA-31T Cheyenne", "PAY2": "Piper PA-31T Cheyenne",
    "PAY3": "Piper PA-31T Cheyenne", "PAY4": "Piper PA-31T Cheyenne", "E45X": "Embraer ERJ family",
    "GLF2": "Grumman Gulfstream II", "GLF3": "Gulfstream III", "G150": "Gulfstream G150",
    "C240": "Cessna 400", "FOX": "Denney Kitfox", "EV97": "Evektor EV-97 Eurostar",
    "PIVI": "Pipistrel Virus", "PISI": "Pipistrel Sinus", "CH75": "Zenith STOL CH 750",
    "SVNH": "ICP Savannah", "KR2": "Rand Robinson KR-2", "UH12": "Hiller OH-23 Raven",
    "T18": "Thorp T-18", "EUFI": "Eurofighter Typhoon", "F260": "SIAI-Marchetti SF.260",
    "EUPA": "Europa XS", "PA17": "Piper PA-15 Vagabond", "WACF": "Waco F series",
    "L39": "Aero L-39 Albatros", "C42": "Ikarus C42", "FA62": "Fairchild PT-19",
    "AT3P": "Air Tractor AT-301", "C320": "Cessna 310",
    "GLID": "", "GND": "", "BALL": "", "ULAC": "", "DRON": "", "ZZZZ": "", "GLIM": "",
    "GYRO": "", "SHIP": "", "UHEL": "", "TWR": "", "SERV": "", "EMER": "", "GRND": "",
}

AIRCRAFT_DESC = re.compile(
    r"aircraft|airplane|aeroplane|airliner|helicopter|glider|sailplane|airship|blimp|"
    r"\bjet\b|jetliner|biplane|monoplane|trainer|fighter|bomber|seaplane|floatplane|"
    r"flying boat|amphibian|gyroplane|gyrocopter|autogyro|rotorcraft|tiltrotor|"
    r"unmanned aerial|\buav\b|drone|bizjet|airlifter|ultralight|microlight|"
    r"motor ?glider|warbird|interceptor|tanker|turboprop|aerobatic|light-sport|"
    r"\bstol\b|\bplane\b",
    re.I,
)
NOT_AIRCRAFT_DESC = re.compile(
    r"aircraft engine|aero ?engine|engine family|^(turbofan|turbojet|turboshaft|piston) engine|"
    r"^engine|manufacturer|company|corporation|\bairlines?\b|airport|air force base|"
    r"disambiguation|"
    r"\bship\b|\bboat\b|automobile|\bcar\b|motorcycle|\bfilm\b|\balbum\b|\bsong\b|"
    r"squadron|\bwing\b of|aerospace (company|firm)|^list of|missile|rocket|spacecraft|"
    r"aircraft carrier|accident|crash|incident",
    re.I,
)
# File name words that mean it isn't a photo of the aircraft.
BAD_FILE_WORDS = {
    "drawing", "diagram", "3view", "3views", "three", "silhouette", "logo", "map",
    "cutaway", "schematic", "sketch", "blueprint", "cockpit", "panel", "instrument",
    "instruments", "engine", "interior", "cabin", "insignia", "emblem", "badge", "stamp",
    "poster", "advert", "brochure", "patent", "plan", "plans", "line", "lineart", "svg",
    "seat", "seats", "dashboard", "flightdeck", "deck", "museum_model", "toy", "kit",
    "wreck", "wreckage", "crash", "crashed", "accident", "remains", "nose", "tail",
    "wing", "gear", "propeller", "rotor", "detail", "closeup", "profile", "graphic",
}
BAD_FILE_PHRASES = ("3-view", "3_view", "three-view", "three_view", "flight_deck", "line_drawing")


def log(*a):
    print(*a, flush=True)


def http_json(url: str, params: dict | None = None, retries: int = 4):
    if params:
        url = url + "?" + urllib.parse.urlencode(params)
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": UA})
            with urllib.request.urlopen(req, timeout=30) as r:
                return json.loads(r.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            if e.code == 404:
                return None
            if e.code == 429 or e.code >= 500:
                time.sleep(2 + attempt * 3)
                continue
            raise
        except (urllib.error.URLError, TimeoutError, ConnectionError):
            time.sleep(2 + attempt * 3)
    raise RuntimeError(f"failed: {url}")


def http_ok(url: str) -> bool | None:
    """True / False for a definite answer; None when rate limited or unreachable
    (not cached, and the image is kept: a 429 says nothing about the file)."""
    for attempt in range(4):
        try:
            req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": UA})
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status == 200
        except urllib.error.HTTPError as e:
            if e.code == 429 or e.code >= 500:
                time.sleep(3 + attempt * 4)
                continue
            return False
        except (urllib.error.URLError, TimeoutError, ConnectionError):
            time.sleep(3 + attempt * 4)
    return None


class Cache:
    """JSON file per API request kind, so a re-run doesn't hit Wikipedia again."""

    def __init__(self, name: str, refresh: bool):
        self.path = CACHE / f"{name}.json"
        self.data = {}
        if self.path.is_file() and not refresh:
            self.data = json.loads(self.path.read_text(encoding="utf-8"))
        self.dirty = 0

    def get(self, key):
        return self.data.get(key)

    def put(self, key, value):
        self.data[key] = value
        self.dirty += 1
        if self.dirty >= 25:
            self.save()

    def save(self):
        if self.dirty:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            self.path.write_text(json.dumps(self.data, ensure_ascii=False), encoding="utf-8")
            self.dirty = 0


def load_types(csv_path: Path) -> dict[str, tuple[str, int]]:
    text = icao.load_csv_text(csv_path)
    names: dict[str, Counter] = defaultdict(Counter)
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        parts = line.split(";")
        if len(parts) < 5:
            continue
        code = parts[2].strip().upper()
        name = " ".join(parts[4].split())
        if not icao.ICAO_TYPE.match(code):
            continue
        names[code][name] += 1
    out = {}
    for code, c in names.items():
        name = c.most_common(1)[0][0]
        out[code] = (name, sum(c.values()))
    return out


def norm(s: str) -> str:
    """Lowercase ASCII letters and digits only; accents dropped ("Zlín" -> "zlin")."""
    s = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode("ascii")
    return re.sub(r"[^a-z0-9]", "", s.lower())


def model_keys(name: str) -> tuple[list[str], list[str]]:
    """(digit keys, word keys) a matching article title must contain.

    "PIPER PA-28-140/150/160/180" -> (["pa28140150160180", "pa28", "140", ...], [])
    "BEECH 35 Bonanza" -> (["35"], ["bonanza"])
    """
    words = name.replace("/", " / ").split()
    digit, alpha = [], []
    for w in words[1:]:
        if w == "/":
            continue
        n = norm(w)
        if not n:
            continue
        if any(ch.isdigit() for ch in n):
            digit.append(n)
            parts = [norm(p) for p in w.split("-") if norm(p)]
            if len(parts) >= 2:
                digit.append(parts[0] + parts[1])  # PA-28-181 -> pa28
            if parts:
                digit.append(parts[-1])
        elif len(n) >= 4 and n not in {"turbo", "super", "special", "series", "model", "aircraft"}:
            alpha.append(n)
    seen = set()
    # Letters+digits ("pa28", "m20") or 3+ digits: "26" alone matched the C-26 for an M-26.
    digit = [d for d in digit
             if (len(d) >= 3 or (len(d) >= 2 and re.search(r"[a-z]", d)))
             and not (d in seen or seen.add(d))]
    return digit, alpha


# Same idea as kMakerGroups in src/services/photo_type_match.cpp, plus the renames
# seen in homebuilt / light aircraft articles (Christen -> Aviat, Zenair -> Zenith ...).
MAKER_GROUPS = [
    "aerospatiale|eurocopter|airbushelicopters|sudaviation|mbb|messerschmitt|atr",
    "beech|raytheon|hawker|textron", "canadair|bombardier|learjet",
    "mcdonnell|douglas|boeing|hughes|mdhelicopters|stearman", "cessna|reims|textron",
    "grumman|gulfstream|iai|israel", "rockwell|northamerican|aerocommander|commander|ayres|thrush",
    "agusta|agustawestland|leonardo|westland", "sikorsky|lockheed|pzl|schweizer",
    "fairchild|swearingen|dornier|saab", "socata|daher|morane|quest|kodiak", "embraer|neiva",
    "bellanca|americanchampion|champion|aeronca", "avro|britishaerospace|bae|hawkersiddeley|scottish",
    "bell|textron|agusta", "dassault|breguet", "pilatus|brittennorman",
    "dehavilland|dhc|viking|bombardier", "erco|ercoupe|alon|forney|aircoupe|mooney",
    "diamond|hoffmann", "christen|aviat|pitts", "zenair|zenith|amd|heintz",
    "rotorsport|autogyro", "greatplains|monnett", "grega|pietenpol", "colomban|dynaero|mcr",
    "millicer|aesl|victa|airtourer", "robin|apex", "fournier|slingsby",
    "sukhoi|yakovlev|superjet", "tlultralight|tl", "nhi|nhindustries", "rans", "vans",
    "airtractor|tractor", "cubcrafters",
]
WEAK_MAKERS = {"american", "british", "united", "general", "national", "international",
               "north", "aero", "aviation", "aircraft", "airlines", "air", "the", "de", "van"}


def maker_key(name: str) -> str:
    words = [norm(w) for w in name.split()]
    if not words:
        return ""
    if (len(words[0]) < 4 or words[0] in WEAK_MAKERS) and len(words) > 1:
        return words[0] + words[1]  # "AIR TRACTOR" -> "airtractor"
    return words[0]


def maker_matches(name: str, text: str) -> bool:
    """The article (title + description) names the type's maker or a related one."""
    m = maker_key(name)
    if len(m) < 4 or m in WEAK_MAKERS:
        return True  # nothing reliable to compare
    t = norm(text)
    if m in t or m[:5] in t:
        return True
    for g in MAKER_GROUPS:
        items = g.split("|")
        if any(m.startswith(i) or i.startswith(m) for i in items if len(i) >= 3):
            if any(i in t for i in items if len(i) >= 3):
                return True
    return False


def title_matches(name: str, *titles: str) -> bool:
    digit, alpha = model_keys(name)
    for t in titles:
        if not t:
            continue
        nt = norm(t)
        if digit and any(d in nt for d in digit):
            return True
        if not digit and alpha and any(a in nt for a in alpha):
            return True
        if digit and alpha and any(a in nt for a in alpha) and not re.search(r"\d", nt):
            return True  # "Beechcraft Bonanza" for "BEECH 35 Bonanza"
    return False


def search_query(name: str) -> list[str]:
    q = name.replace("/", " ")
    words = q.split()
    maker = words[0].capitalize() if words else ""
    fixes = {"Beech": "Beechcraft", "Vans": "Van's Aircraft", "Aerospatiale": "Aérospatiale",
             "Mbb": "MBB", "Bae": "BAe", "Socata": "SOCATA", "Pzl": "PZL", "Ces": "Cessna"}
    maker = fixes.get(maker, maker)
    rest = " ".join(words[1:])
    out = [f"{maker} {rest}".strip()]
    if len(words) > 2:
        out.append(f"{maker} {words[1]}")
    return out


def parse_designator_list() -> dict[str, str]:
    d = http_json(API, {"action": "parse", "page": "List of aircraft type designators",
                        "prop": "text", "format": "json", "formatversion": "2"})
    html = d["parse"]["text"]
    out: dict[str, str] = {}
    for row in re.findall(r"<tr>(.*?)</tr>", html, flags=re.S):
        cells = re.findall(r"<td[^>]*>(.*?)</td>", row, flags=re.S)
        if len(cells) < 3:
            continue
        code = re.sub(r"<[^>]+>|\s", "", cells[0]).upper()
        m = re.search(r'<a href="/wiki/[^"]+" title="([^"]+)"', cells[2])
        if icao.ICAO_TYPE.match(code) and m and code not in out:
            out[code] = m.group(1).replace("&amp;", "&").replace("&#39;", "'")
    return out


def resolve_titles(titles: list[str], cache: Cache) -> None:
    """Fill cache[title] = page info (canonical title, description, lead image)."""
    todo = [t for t in dict.fromkeys(titles) if cache.get(t) is None]
    for i in range(0, len(todo), 50):
        batch = todo[i:i + 50]
        d = http_json(API, {
            "action": "query", "format": "json", "formatversion": "2", "redirects": "1",
            "titles": "|".join(batch), "prop": "description|pageimages|pageprops",
            "piprop": "original|name", "ppprop": "disambiguation",
        })
        q = d.get("query", {})
        alias = {}
        for n in q.get("normalized", []):
            alias[n["from"]] = n["to"]
        redir = {r["from"]: r["to"] for r in q.get("redirects", [])}
        pages = {p.get("title"): p for p in q.get("pages", [])}
        for t in batch:
            cur = alias.get(t, t)
            cur = redir.get(cur, cur)
            p = pages.get(cur)
            if p is None or p.get("missing") or p.get("invalid"):
                cache.put(t, {"missing": True})
                continue
            orig = p.get("original") or {}
            cache.put(t, {
                "title": p["title"],
                "description": p.get("description", ""),
                "disambiguation": "disambiguation" in (p.get("pageprops") or {}),
                "image": orig.get("source", ""), "width": orig.get("width", 0),
                "height": orig.get("height", 0), "file": p.get("pageimage", ""),
            })
        time.sleep(0.2)
    cache.save()


def file_ok(fname: str, width: int, height: int) -> str:
    """'' if the file looks like a usable photo, else why not."""
    low = fname.lower()
    if not re.search(r"\.(jpe?g)$", low):
        return "not jpeg"
    if any(p in low for p in BAD_FILE_PHRASES):
        return "drawing/detail"
    words = set(re.split(r"[^a-z0-9]+", low))
    if words & BAD_FILE_WORDS:
        return "drawing/detail"
    if width < 300 or height < 150:
        return "too small"
    aspect = width / max(1, height)
    if aspect < 1.05 or aspect > 3.6:
        return "not landscape"
    return ""


def is_aircraft_page(info: dict) -> str:
    if not info or info.get("missing"):
        return "missing"
    if info.get("disambiguation"):
        return "disambiguation"
    desc = info.get("description", "")
    if NOT_AIRCRAFT_DESC.search(desc) or not AIRCRAFT_DESC.search(desc):
        return f"description '{desc}'"
    return ""


def wiki_path(url: str) -> str:
    """https://upload.wikimedia.org/wikipedia/commons/a/ae/X.jpg?.. -> commons/a/ae/X.jpg
    (also accepts .../commons/thumb/a/ae/X.jpg/3840px-X.jpg)."""
    u = url.split("?", 1)[0]
    m = re.search(r"/wikipedia/([a-z]+)/(?:thumb/)?([0-9a-f])/([0-9a-f]{2})/([^/]+)", u)
    if not m:
        return ""
    return f"{m.group(1)}/{m.group(2)}/{m.group(3)}/{m.group(4)}"


def article_alt_images(title: str, name: str, cache: Cache) -> dict | None:
    """Another JPEG in the article that names the model (lead image unusable)."""
    key = "alt:" + title
    hit = cache.get(key)
    if hit is None:
        d = http_json(API, {
            "action": "query", "format": "json", "formatversion": "2", "titles": title,
            "generator": "images", "gimlimit": "60", "prop": "imageinfo",
            "iiprop": "url|size|mime",
        })
        files = []
        for p in (d or {}).get("query", {}).get("pages", []):
            ii = (p.get("imageinfo") or [{}])[0]
            files.append({"file": p.get("title", "").removeprefix("File:"),
                          "url": ii.get("url", ""), "width": ii.get("width", 0),
                          "height": ii.get("height", 0)})
        hit = {"files": files}
        cache.put(key, hit)
        time.sleep(0.2)
    digit, alpha = model_keys(name)
    keys = digit + alpha + [norm(w) for w in title.split()[1:] if len(norm(w)) >= 3]
    for f in hit["files"]:
        nf = norm(f["file"])
        if not any(k in nf for k in keys):
            continue
        if file_ok(f["file"], f["width"], f["height"]):
            continue
        return f
    return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--refresh", action="store_true", help="ignore tools/.cache/type_photos")
    ap.add_argument("-i", "--input", type=Path, default=None, help="aircraft.csv(.gz)")
    ap.add_argument("--no-verify", action="store_true", help="skip the HEAD check of each image")
    args = ap.parse_args()

    csv_path = args.input or icao.cache_path()
    if not csv_path.is_file():
        log(f"downloading {icao.TAR1090_CSV_URL}")
        icao.download_csv(icao.TAR1090_CSV_URL, csv_path)
    types = load_types(csv_path)
    log(f"{len(types)} type designators")

    pages = Cache("pages", args.refresh)
    searches = Cache("search", args.refresh)
    heads = Cache("heads", args.refresh)

    listed = searches.get("__designator_list__")
    if listed is None:
        listed = parse_designator_list()
        searches.put("__designator_list__", listed)
    log(f"designator list article: {len(listed)} codes")

    # Pass 1: candidate titles per code.
    cands: dict[str, list[tuple[str, str]]] = {}
    for code, (name, _n) in sorted(types.items(), key=lambda kv: -kv[1][1]):
        if code in CURATED:
            cands[code] = [(CURATED[code], "curated")] if CURATED[code] else []
            continue
        lst = []
        if code in listed:
            lst.append((listed[code], "list"))
        if len(name.split()) >= 2:
            for q in search_query(name):
                res = searches.get(q)
                if res is None:
                    d = http_json(API, {"action": "query", "format": "json", "formatversion": "2",
                                        "list": "search", "srsearch": q, "srlimit": "6",
                                        "srprop": "redirecttitle"})
                    res = [{"title": r["title"], "redirect": r.get("redirecttitle", "")}
                           for r in (d or {}).get("query", {}).get("search", [])]
                    searches.put(q, res)
                    time.sleep(0.15)
                for r in res:
                    if title_matches(name, r["title"], r["redirect"]):
                        lst.append((r["title"], "search"))
        cands[code] = lst
    searches.save()

    resolve_titles([t for lst in cands.values() for t, _ in lst], pages)

    # Pass 2: first candidate that is an aircraft article with a usable photo.
    rows = []
    reasons = Counter()
    for code, (name, count) in sorted(types.items()):
        chosen = None
        why = "no candidate"
        for title, src in cands.get(code, []):
            info = pages.get(title) or {}
            bad = is_aircraft_page(info)
            if bad and src == "curated" and not info.get("missing") and not info.get("disambiguation"):
                bad = ""  # hand-checked: trust it even if the description is unusual
            if not bad and src == "search" and not maker_matches(
                    name, info.get("title", "") + " " + info.get("description", "")):
                bad = f"maker not in '{info.get('title')}'"
            if bad:
                why = f"{src}: {bad}"
                continue
            fname = info.get("image", "").split("?")[0].rsplit("/", 1)[-1]
            fname = urllib.parse.unquote(fname)
            m = re.match(r"\d+px-(.*)$", fname)
            if m:
                fname = m.group(1)
            img = {"file": fname, "url": info.get("image", ""),
                   "width": info.get("width", 0), "height": info.get("height", 0)}
            bad_img = file_ok(img["file"], img["width"], img["height"]) if img["url"] else "no image"
            if bad_img:
                alt = article_alt_images(info["title"], name, pages)
                if alt is None:
                    why = f"{src}: lead image {bad_img}, no other photo"
                    continue
                img = alt
                src += "+alt"
            path = wiki_path(img["url"])
            if not path:
                why = f"{src}: unparsed url {img['url']}"
                continue
            chosen = (info["title"], src, info.get("description", ""), img, path)
            break
        if chosen is None:
            reasons[why.split(":")[0] if why != "no candidate" else why] += 1
            rows.append({"code": code, "count": count, "name": name, "title": "", "source": "",
                         "description": "", "file": "", "width": "", "height": "", "path": "",
                         "note": why})
            continue
        title, src, desc, img, path = chosen
        rows.append({"code": code, "count": count, "name": name, "title": title, "source": src,
                     "description": desc, "file": img["file"], "width": img["width"],
                     "height": img["height"], "path": path, "note": ""})
    pages.save()

    # Pass 3: the image URL the device will request must answer 200.
    for r in rows:
        if not r["path"]:
            continue
        use_thumb = int(r["width"]) > THUMB_W
        r["path"] = ("+" if use_thumb else "=") + r["path"]
        if args.no_verify:
            continue
        url = device_url(r["path"])
        ok = heads.get(url)
        if ok is None:
            ok = http_ok(url)
            if ok is not None:
                heads.put(url, ok)
            time.sleep(0.05)
        if ok is False:
            r["note"] = f"image HEAD failed {url}"
            r["path"] = ""
    heads.save()

    write_outputs(rows)
    have = [r for r in rows if r["path"]]
    total = sum(r["count"] for r in rows)
    covered = sum(r["count"] for r in have)
    by_src = Counter(r["source"].split("+")[0] for r in have)
    log(f"types with a verified type photo: {len(have)} / {len(rows)} "
        f"({covered * 100 / max(1, total):.1f}% of registered airframes)")
    log(f"  by source: {dict(by_src)}  alt images: {sum('+alt' in r['source'] for r in have)}")
    log(f"  unique images: {len({r['path'] for r in have})}")
    log(f"  misses: {dict(reasons)}")
    return 0


def device_url(path: str) -> str:
    """Mirror of typePhotoUrl() in src/services/aircraft_photo.cpp."""
    mode, p = path[0], path[1:]
    if mode == "=":
        return f"https://upload.wikimedia.org/wikipedia/{p}"
    project, rest = p.split("/", 1)
    fname = rest.rsplit("/", 1)[-1]
    return f"https://upload.wikimedia.org/wikipedia/{project}/thumb/{rest}/{THUMB_W}px-{fname}"


def write_outputs(rows: list[dict]) -> None:
    have = sorted((r for r in rows if r["path"]), key=lambda r: r["code"])
    pool: list[bytes] = []
    offsets: dict[str, int] = {}
    size = 0
    for r in have:
        p = r["path"]
        if p not in offsets:
            # Percent-encode non-ASCII so the device can use it in a URL as is.
            # (the path is already %-encoded as in the image URL; this only catches
            # a stray non-ASCII character)
            enc = urllib.parse.quote(p, safe="%+=/_-.,()'!~*")
            b = enc.encode("ascii") + b"\0"
            offsets[p] = size
            pool.append(b)
            size += len(b)
    if size >= 1 << 24:
        raise SystemExit("pool too large")
    blob = b"".join(pool)
    lines = []
    for i in range(0, len(blob), 20):
        lines.append("  " + ", ".join(f"0x{c:02x}" for c in blob[i:i + 20]) + ",")
    rows_c = "\n".join(f'  {{"{r["code"]}", {offsets[r["path"]]}u}},' for r in have)

    header = f"""#pragma once
// Generated by tools/type_photos_to_header.py — do not edit; run the tool again.
// ICAO type designator -> Wikimedia photo of that aircraft type ({len(have)} types,
// {len(pool)} images). Paths are "<project>/<h>/<hh>/<file>" with a mode prefix:
// '+' = ask for the {THUMB_W} px thumbnail, '=' = the original is small, use it as is.

#include <cstddef>
#include <cstdint>

namespace data::type_photos {{

constexpr size_t kCount = {len(have)};
constexpr int kThumbWidth = {THUMB_W};

struct Entry {{
  char code[5];
  uint32_t path_offset;
}};

extern const char kPaths[];
extern const Entry kTypes[kCount];  // sorted by code

}}  // namespace data::type_photos
"""
    cpp = f"""// Generated by tools/type_photos_to_header.py — do not edit; run the tool again.
#include "data/type_photos.h"

#include <pgmspace.h>

namespace data::type_photos {{

const char kPaths[] PROGMEM = {{
{chr(10).join(lines)}
}};

const Entry kTypes[kCount] PROGMEM = {{
{rows_c}
}};

}}  // namespace data::type_photos
"""
    (ROOT / "include" / "data" / "type_photos.h").write_text(header, encoding="utf-8")
    (ROOT / "src" / "data" / "type_photos.cpp").write_text(cpp, encoding="utf-8")
    with (TOOLS / "type_photos.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["code", "count", "name", "title", "source",
                                          "description", "file", "width", "height", "path",
                                          "note"])
        w.writeheader()
        for r in sorted(rows, key=lambda r: (-int(r["count"]), r["code"])):
            w.writerow(r)
    log(f"wrote include/data/type_photos.h, src/data/type_photos.cpp ({len(blob)} B paths, "
        f"{len(have) * 12} B index), tools/type_photos.csv")


if __name__ == "__main__":
    raise SystemExit(main())
