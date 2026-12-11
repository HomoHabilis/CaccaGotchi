"""Italian commands for the pet's actions, recognised without the LLM.

Qwen3.5-4B decides badly whether to act: 10/14 on tool_prompt_test.py whatever the prompt
(it says "pulisco il pavimento" without calling the tool, or drinks when asked "hai sete?").
The pet has a handful of actions, so clear commands are matched here; the tool runs at once
and the LLM only phrases the answer from its result. Questions never match. Anything else
(playing, logging the owner's poop, unclear requests) still goes to the LLM with its tools.

    from intents import match, status_line
    match("Dammi da mangiare una mela.")  # -> ("self.pet.feed", {"food": 1})
"""
import json, re, unicodedata


def _norm(s):
    s = unicodedata.normalize("NFKD", s.lower())
    return "".join(c for c in s if not unicodedata.combining(c))


QUESTION_START = re.compile(r"^(hai|sei|vuoi|devi|ti va|come|quanto|quanti|quando|perche|cosa|che|chi|dove|posso|puoi)\b")
FRUIT_VEG = re.compile(r"\b(mel[ae]|banan\w*|per[ae]|aranc\w*|frutt\w*|fragol\w*|uva|verdur\w*|insalat\w*|carot\w*|broccol\w*|zucchin\w*|pomodor\w*|spinac\w*|kiwi|pesc[ah]\w*|ciliegi\w*)\b")
SWEETS = re.compile(r"\b(caramell\w*|dolc\w*|merendin\w*|biscott\w*|cioccolat\w*|gelat\w*|tort[ae]|snack|patatin\w*|caramelle|nutella|crostat\w*)\b")

RULES = [  # (pattern on the normalised text, tool); the first match wins
    (re.compile(r"\b(dammi|dai|ti do|prendi|tieni|mangia|mangi|mangiamo|mangiati|ecco)\b.*\b(da bere|acqua|bevi\w*)\b|"
                r"\b(bevi|beviamo|bevete|bevi un po)\b"), "self.pet.drink"),
    (re.compile(r"\b(dammi da mangiare|ti do da mangiare|mangia|mangi|mangiate|mangiamo|mangiati|ti preparo|ecco)\b|"
                r"\b(dammi|ti do|prendi|tieni)\b.*\b(" + FRUIT_VEG.pattern[3:-3] + "|" + SWEETS.pattern[3:-3] +
                r"|pasta|pizza|pane|riso|carne|pesce|pollo|minestr\w*|zupp\w*|pasto|cena|pranzo|colazione)\b"),
     "self.pet.feed"),
    (re.compile(r"\b(puliamo|pulisci|pulisco|pulire|ripulisc\w*|ripuliamo|tira lo sciacquone|sciacquone)\b"), "self.pet.flush"),
    (re.compile(r"\b(portami|ti porto|andiamo|vai|porto)\b.*\b(bagno|vasino|water|gabinetto)\b|\bfai (la )?(cacca|pupu|pipi)\b"),
     "self.pet.potty"),
    (re.compile(r"\b(prendi|ti do|dammi|ecco)\b.*\b(medicin\w*|sciropp\w*|pillol\w*)\b|\bcurati\b|\bti curo\b"),
     "self.pet.medicine"),
]


# Speech-recognition slips seen on real recordings (Parakeet), mapped back. Listed one by one:
# fuzzy matching would also turn "parliamo" into "puliamo" or "dimmi" into "dammi".
SLIPS = {"dami": "dammi", "davmi": "dammi", "puriamo": "puliamo", "furiamo": "puliamo", "pugliamo": "puliamo",
         "pugliavo": "puliamo", "purisci": "pulisci", "furisci": "pulisci"}


def match(text):
    """The tool and arguments for a clear command, or None."""
    t = " ".join(SLIPS.get(w, w) for w in re.findall(r"[\w']+|[?!.,]", _norm(text)))
    t = re.sub(r" ([?!.,])", r"\1", t).strip()
    if not t or t.endswith("?") or QUESTION_START.match(t):
        return None
    for pattern, tool in RULES:
        if pattern.search(t):
            if tool == "self.pet.feed":
                food = 1 if FRUIT_VEG.search(t) else 2 if SWEETS.search(t) else 0
                return tool, {"food": food}
            return tool, {}
    return None


VOICE_NAMES = ["Marco", "Bruno", "Cucciolo", "Giulia", "User"]  # firmware PET_VOICE_NAMES, same order
VOICE_WORDS = [  # what the owner may say for each voice
    r"marco|uomo|maschil\w*|normale",
    r"bruno|profond\w*|grav\w*|bass[ao]|orco",
    r"cucciol\w*|acut\w*|buff\w*|bambin\w*|piccol\w*|stridul\w*|cartone",
    r"giulia|donna|femminil\w*|ragazza",
    r"user|utente|(la )?mia voce|voce mia|come me|clonat\w*",  # the owner's own voice (clone_voice.sh)
]


def match_voice(text, current=0):
    """The voice index asked for ("cambia voce", "parla con la voce di Giulia", "usa una voce
    da cucciolo"), or None. Questions ("che voce hai?") are left to the LLM."""
    t = _norm(text).strip()
    if t.endswith("?") or "voce" not in t and "voci" not in t:
        return None
    if not re.search(r"\b(cambia\w*|usa|metti|parla|prendi|fammi|voglio|passa|prova)\b", t):
        return None
    for i, words in enumerate(VOICE_WORDS):
        if re.search(r"\b(" + words + r")\b", t):
            return i
    if re.search(r"\b(cambia\w*|un altra|un'altra|altra|nuova|prossima)\b", t):
        return (current + 1) % len(VOICE_NAMES)
    return None


MOOD = {"happy": "felice", "ok": "tranquillo", "sad": "triste", "hungry": "affamato", "thirsty": "assetato",
        "needs_potty": "scappa la cacca", "sick": "malato", "sleeping": "addormentato"}  # pet.c pet_status_json
STAGE = {"egg": "uovo", "baby": "neonato", "kid": "piccolo", "teen": "ragazzo", "adult": "adulto", "gone": "andato via"}


def status_line(status_json):
    """The pet's get_status JSON as a short Italian line (fewer tokens for the LLM to read)."""
    try:
        s = json.loads(status_json)
    except (ValueError, TypeError):
        return str(status_json)
    days = s.get("age_days", "?")
    parts = [f"{days} {'giorno' if days == 1 else 'giorni'} di vita ({STAGE.get(s.get('stage'), s.get('stage'))})",
             f"umore {MOOD.get(s.get('mood'), s.get('mood'))}"]
    if s.get("asleep"):
        parts.append("stai dormendo")
    if s.get("sick"):
        parts.append("sei malato")
    for key, label in (("fullness", "sazietà"), ("hydration", "acqua"), ("happiness", "felicità"), ("health", "salute")):
        if key in s:
            parts.append(f"{label} {s[key]}%")
    parts.append("devi andare in bagno" if s.get("needs_potty") else "non devi andare in bagno")
    if s.get("floor_poops"):
        parts.append(f"{s['floor_poops']} cacche per terra")
    if isinstance(s.get("voice"), int) and 0 <= s["voice"] < len(VOICE_NAMES):
        parts.append("la tua voce: quella del padrone (copiata)" if VOICE_NAMES[s["voice"]] == "User"
                     else f"la tua voce: {VOICE_NAMES[s['voice']]}")
    if s.get("just_happened"):
        parts.append(f"è appena successo: {s['just_happened']}")
    return ", ".join(parts)
