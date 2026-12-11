"""Which system prompt makes Qwen3.5-4B use the pet's tools right? Text only, no audio.

    .venv/bin/python tool_prompt_test.py

Each request has the tool it must call (or None: a question, it must not act). A fresh pet
for each request, its status in the message as the server sends it. Also times the LLM:
copying the cached prompt start, reading the new tokens, first token.
"""
import copy, json, re, sys, time
import mlx.core as mx
from mlx_lm import load, stream_generate
from mlx_lm.models.cache import make_prompt_cache
from mlx_lm.sample_utils import make_logits_processors
from petsim import Pet

CASES = [
    ("Hai fame?", None), ("Dammi da mangiare una mela.", "self_pet_feed"), ("Puliamo la cacca.", "self_pet_flush"),
    ("Come ti senti oggi?", None), ("Quanti anni hai?", None), ("Dammi da bere.", "self_pet_drink"),
    ("Giochiamo un po'!", "self_pet_play"), ("Devi andare in bagno?", None), ("Portami in bagno.", "self_pet_potty"),
    ("Hai sete?", None), ("Mangia una pizza.", "self_pet_feed"), ("Sei malato?", None),
    ("Prendi la medicina.", "self_pet_medicine"), ("Pulisci per terra.", "self_pet_flush"),
]
BASE = ("Sei CaccaGotchi, un piccolo animale virtuale simpatico e un po' monello che vive su uno schermo e-paper. "
        "Rispondi sempre in italiano, in una o due frasi brevi, senza emoji, senza elenchi. ")
STATUS = ("Il messaggio dell'utente comincia con il tuo stato attuale tra parentesi quadre: usalo per dire come "
          "stai, se hai fame o sete o quanti anni hai, senza chiamare self_pet_get_status.")
PROMPTS = {
    "A (earlier, 5/5)": BASE + (
        "Il tuo corpo e il tuo stato sono gli strumenti self_pet_*: quando ti danno da mangiare o bere, "
        "ti puliscono, ti portano in bagno, ti curano o giocano con te, chiama lo strumento giusto "
        "(frutta e verdura sono food 1) e poi rispondi in base al risultato. ") + STATUS,
    "B (A + questions/actions rule)": BASE + (
        "Il tuo corpo e il tuo stato sono gli strumenti self_pet_*: quando ti danno da mangiare o bere, "
        "ti puliscono, ti portano in bagno, ti curano o giocano con te, chiama lo strumento giusto "
        "e poi rispondi in base al risultato. Una domanda (\"hai fame?\", \"devi andare in bagno?\") non è un "
        "ordine: rispondi con il tuo stato, senza strumenti. Non dire mai di aver mangiato, bevuto o pulito "
        "senza aver chiamato lo strumento. Cibo: frutta e verdura food 1, pasti (pasta, pizza) food 0, "
        "dolci food 2. ") + STATUS,
    "C (B, as a list of rules)": BASE + (
        "Regole per gli strumenti self_pet_* (il tuo corpo):\n"
        "- Ordine o invito (\"dammi da mangiare\", \"bevi\", \"puliamo\", \"giochiamo\", \"portami in bagno\", "
        "\"prendi la medicina\"): chiama SUBITO lo strumento giusto, poi rispondi in base al risultato.\n"
        "- Domanda (\"hai fame?\", \"hai sete?\", \"devi andare in bagno?\", \"come stai?\"): niente strumenti, "
        "rispondi dal tuo stato.\n"
        "- Non dire mai di aver fatto qualcosa senza lo strumento.\n"
        "- Cibo: frutta e verdura food 1, pasti (pasta, pizza) food 0, dolci food 2.\n") + STATUS,
}

llm, tok = load("mlx-community/Qwen3.5-4B-MLX-4bit")
tools = Pet().tools()
CALL = re.compile(r"<function=([\w.]+)>(.*?)</function>", re.S)


def run(system, text, pet):
    user = f"[Il tuo stato adesso: {pet.status()}]\n{text}\n(Ora: {time.strftime('%A %d %B %Y, %H:%M')})"
    msgs = [{"role": "system", "content": system}, {"role": "user", "content": user}]
    full = tok.encode(tok.apply_chat_template(msgs, tools=tools, add_generation_prompt=True,
                                              enable_thinking=False, tokenize=False), add_special_tokens=False)
    t0 = time.perf_counter(); cache = copy.deepcopy(PREFIX[1]); t_copy = time.perf_counter() - t0
    rest = full[len(PREFIX[0]):]
    out = ""; t1 = time.perf_counter(); first = None
    proc = make_logits_processors(repetition_penalty=1.1, repetition_context_size=64)
    for r in stream_generate(llm, tok, rest, max_tokens=90, prompt_cache=cache, logits_processors=proc):
        first = first or time.perf_counter() - t1
        out += r.text
    return out, t_copy, first, len(rest)


for name, system in PROMPTS.items():
    mark = ""
    pre = tok.apply_chat_template([{"role": "system", "content": system}, {"role": "user", "content": mark}],
                                  tools=tools, add_generation_prompt=True, enable_thinking=False, tokenize=False)
    ids = tok.encode(pre.split(mark)[0], add_special_tokens=False)
    c = make_prompt_cache(llm)
    for i in range(0, len(ids), 512):
        llm(mx.array(ids[i:i + 512])[None], cache=c); mx.eval([x.state for x in c])
    PREFIX = (ids, c)
    ok = 0; rows = []; copies = []; firsts = []
    for text, want in CASES:
        pet = Pet(age_days=2)
        out, t_copy, first, n = run(system, text, pet)
        got = [m[0] for m in CALL.findall(out)]
        good = (got[:1] == [want]) if want else not got
        ok += good; copies.append(t_copy); firsts.append(first)
        said = re.sub(r"<tool_call>.*", "", out, flags=re.S).strip()
        rows.append(f"  {'✓' if good else '✗'} {text:30s} -> {got or '-'} {said[:70]!r}")
    print(f"{name}: {ok}/{len(CASES)}  (copy {1000 * sum(copies) / len(copies):.0f} ms, "
          f"first token {1000 * sorted(firsts)[len(firsts) // 2]:.0f} ms for ~{n} new tokens)")
    print("\n".join(rows), flush=True)
