"""What the pet remembers about its owner: short facts, one file per pet (by the board's MAC).

The facts go into the system prompt, which the server caches: they cost nothing per turn.
When a fact changes, the cache is rebuilt between turns (~2.5 s on the MLX thread).

    from memory import Memory, match_memory
    m = Memory("aa:bb:cc:dd:ee:ff")
    match_memory("Ricordati che la mia frase preferita è carpe diem")
    # -> ("save", "Il padrone ti ha chiesto di ricordare: la sua frase preferita è carpe diem", None)
"""
import json, os, re, time, unicodedata

DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "memory")
MAX_FACTS = 40


def _norm(s):
    s = unicodedata.normalize("NFKD", s.lower())
    return re.sub(r"[^\w ]", "", "".join(c for c in s if not unicodedata.combining(c))).strip()


class Memory:
    def __init__(self, device_id):
        os.makedirs(DIR, exist_ok=True)
        self.path = os.path.join(DIR, re.sub(r"[^\w]", "_", device_id or "unknown") + ".json")
        try:
            self.facts = json.load(open(self.path))
        except (OSError, ValueError):
            self.facts = []

    def _save(self):
        json.dump(self.facts, open(self.path, "w"), ensure_ascii=False, indent=1)

    def add(self, fact, kind=None):
        """Keep one fact per kind (e.g. the owner's name); skip exact repeats."""
        fact = fact.strip().rstrip(".") + "."
        if kind:
            self.facts = [f for f in self.facts if f.get("kind") != kind]
        if any(_norm(f["fact"]) == _norm(fact) for f in self.facts):
            return False
        self.facts.append({"fact": fact, "kind": kind, "t": time.strftime("%Y-%m-%d %H:%M")})
        del self.facts[:-MAX_FACTS]
        self._save()
        return True

    def remove_exact(self, fact):
        """Undo an add (its turn was merged with what the owner said next)."""
        fact = fact.strip().rstrip(".") + "."
        n = len(self.facts)
        self.facts = [f for f in self.facts if f["fact"] != fact]
        if len(self.facts) != n:
            self._save()
        return n - len(self.facts)

    def forget(self, what):
        """Forget everything ("tutto"), or the facts sharing the most words with `what`."""
        w = set(_norm(what).split()) - STOP
        if not w or _norm(what) in ("tutto", "tutto quanto", "ogni cosa"):
            n = len(self.facts); self.facts = []
        else:
            scored = [(len(w & set(_norm(f["fact"]).split())), f) for f in self.facts]
            best = max((s for s, _ in scored), default=0)
            keep = [f for s, f in scored if not best or s < best]
            n = len(self.facts) - len(keep); self.facts = keep
        self._save()
        return n

    def prompt_block(self):
        if not self.facts:
            return ""
        lines = "\n".join("- " + f["fact"] for f in self.facts)
        return ("\n\nCose che ricordi del tuo padrone (usale con naturalezza: chiamalo per nome se lo sai, "
                "senza ripetere sempre tutto; se te le chiede, rispondi da qui):\n" + lines)


STOP = {"il", "lo", "la", "i", "gli", "le", "un", "una", "di", "che", "e", "a", "da", "in", "mio", "mia", "miei",
        "mie", "per", "con", "su", "del", "della", "quello", "quella", "cosa"}

# First person -> about the owner, so a fact reads the same in any later conversation.
PERSON = [(r"\bla mia\b", "la sua"), (r"\bil mio\b", "il suo"), (r"\ble mie\b", "le sue"), (r"\bi miei\b", "i suoi"),
          (r"\bmia\b", "sua"), (r"\bmio\b", "suo"), (r"\bmie\b", "sue"), (r"\bmiei\b", "suoi"),
          (r"\bmi piace\b", "gli piace"), (r"\bmi piacciono\b", "gli piacciono")]

SAVE = re.compile(r"^(?:ti\s+)?(?:ricorda(?:ti)?|tieni a mente|segnati|memorizza|non dimenticare)\s+(?:che\s+|di\s+)?(.+)$", re.I)
NAME = re.compile(r"\b(?:mi chiamo|il mio nome (?:è|e)|chiamami)\s+([A-Za-zÀ-ÿ']+)", re.I)
FORGET = re.compile(r"^(?:dimentica(?:ti)?|cancella|scorda(?:ti)?)\s+(?:che\s+|di\s+)?(.+)$", re.I)


def match_memory(text):
    """("save", fact, kind) / ("forget", what, None) for a clear memory command, else None.
    Questions ("ti ricordi come mi chiamo?") are left to the LLM, which has the facts."""
    t = text.strip().rstrip(".!")
    if t.endswith("?"):
        return None
    m = NAME.search(t)
    if m:
        return "save", f"Il tuo padrone si chiama {m.group(1).strip().title()}", "name"
    m = SAVE.match(t)
    if m:
        fact = m.group(1).strip()
        # Nothing to remember yet ("ricordati questa frase", then a pause): let the turn wait or
        # the LLM ask, instead of saving an empty fact.
        if len(fact.split()) < 3 or re.search(r"\b(questa|questo|quella|quello|una cosa)\b(\s+\w+){0,2}\s*$", fact, re.I):
            return None
        for a, b in PERSON:
            fact = re.sub(a, b, fact, flags=re.I)
        return "save", "Il padrone ti ha chiesto di ricordare: " + fact, None
    m = FORGET.match(t)
    if m:
        return "forget", m.group(1).strip(), None
    return None
