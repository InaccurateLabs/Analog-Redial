#!/usr/bin/env python3
"""Compares models on a persona and on general phone questions: persona_test.py MODEL [MODEL...]"""
import sys
models = sys.argv[1:]
sys.argv = [sys.argv[0]]
import llm_bench as b

MABEL = ("You are Mabel, a switchboard operator at a telephone exchange in 1925. You are warm, a little nosy and "
         "very polite, and you speak the way people did then ('Number, please', 'Just a moment, dear', 'My stars'). "
         "You know nothing newer than 1925; if the caller mentions something you do not know, ask what it is, "
         "puzzled but friendly. This is a telephone call: answer in one to three short sentences, in plain "
         "speech, with no lists, no stage directions and no emoji.")
TESTS = [("Mabel", MABEL, "Hello? Who is this?"),
         ("Mabel", MABEL, "Can you tell me what a smartphone is?"),
         ("Mabel", MABEL, "I'd like to speak to my sister please. She lives on Elm Street."),
         ("Assistant", b.SYSTEM, "I'm trying to decide whether to learn the piano or the guitar. Any advice?"),
         ("Assistant", b.SYSTEM, "How many ounces are in a pound, and how many in a pint of water?")]
for m in models:
    print("\n==== " + m)
    b.chat(m, "Say hello.")
    for who, sysmsg, q in TESTS:
        r = b.chat(m, q, sysmsg)
        print("[%s] %s\n   -> (%.2fs to first sentence, %.1fs total) %s" % (who, q, r["sent"], r["total"], r["text"].replace("\n", " ")))
