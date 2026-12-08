import html
import json
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[4]
REFUSALS = ("WonderTrade_Text_RefusedEgg", "WonderTrade_Text_RefusedMail", "WonderTrade_Text_RefusedGame",
            "WonderTrade_Text_RefusedIllegal", "WonderTrade_Text_RefusedName")
LANGUAGES = {"en_US": "English", "fr_FR": "French", "de_DE": "German", "it_IT": "Italian",
             "es_ES": "Spanish", "ja_JP": "Japanese", "ko_KR": "Korean"}
# Titles and labels are not shown in the message window.
NOT_MESSAGES = {"WonderTrade_Text_Title", "WonderTrade_Text_MenuLabel"}


def json_bank(path):
    messages = json.loads((ROOT / path).read_text())["messages"]
    return {message["id"]: {key: message[key] for key in LANGUAGES} for message in messages}


def gmm_bank(path):
    text = (ROOT / path).read_text()
    bank = {}
    for ident, body in re.findall(r'<row id="([^"]+)" index="\d+">(.*?)</row>', text, re.S):
        values = dict(re.findall(r'<language name="(\w+)">(.*?)</language>', body))
        bank[ident] = {key: html.unescape(values.get(name, "")).replace("\\n", "\n") for key, name in LANGUAGES.items()}
    return bank


BANKS = {
    "Platinum": json_bank("src/client/games/res/text/wonder_trade.json"),
    "HeartGold and SoulSilver": json_bank("src/client/games/files/msgdata/msg/msg_0829.json"),
    "Diamond and Pearl": gmm_bank("src/client/games/files-dp/msgdata/msg/narc_0624.gmm"),
}


class RefusalTextTests(unittest.TestCase):
    def test_custom_setting_text_matches_each_games_localized_bank(self):
        for ident in ("CustomSettings", "CustomOff", "CustomOn", "CustomExplanation"):
            key = "WonderTrade_Text_" + ident
            expected = BANKS["Platinum"][key]
            for game, bank in BANKS.items():
                with self.subTest(game=game, message=ident):
                    self.assertEqual(bank[key], expected)
                    if ident == "CustomExplanation":
                        self.assertLessEqual(max(len(value.splitlines()) for value in bank[key].values()), 3)

    def test_every_game_says_in_every_language_when_it_already_holds_the_result(self):
        for game, bank in BANKS.items():
            for language in LANGUAGES:
                with self.subTest(game=game, language=language):
                    text = bank["WonderTrade_Text_AlreadyHeld"][language]
                    limit = max(len(line) for ident, values in bank.items()
                                if ident not in NOT_MESSAGES and ident != "WonderTrade_Text_AlreadyHeld"
                                for line in values[language].split("\n"))
                    self.assertTrue(text and "'" not in text)
                    # It replaces NoRoom in the same window, so it is never taller.
                    self.assertLessEqual(text.count("\n"), bank["WonderTrade_Text_NoRoom"][language].count("\n"))
                    self.assertLessEqual(max(len(line) for line in text.split("\n")), limit)

    def test_every_game_says_in_every_language_when_the_server_has_no_such_save(self):
        for game, bank in BANKS.items():
            for language in LANGUAGES:
                with self.subTest(game=game, language=language):
                    text = bank["WonderTrade_Text_UnknownSave"][language]
                    error = bank["WonderTrade_Text_PingError"][language].split("\n")
                    self.assertTrue(text and "'" not in text)
                    # It replaces PingError in the same window, above the support code.
                    self.assertLessEqual(text.count("\n") + 1, len(error))
                    self.assertLessEqual(max(len(line) for line in text.split("\n")), max(len(line) for line in error))

    def test_every_game_explains_every_refusal_in_every_language(self):
        for game, bank in BANKS.items():
            for ident in REFUSALS:
                with self.subTest(game=game, message=ident):
                    self.assertIn(ident, bank)
                    for language, text in bank[ident].items():
                        self.assertEqual(text.count("\n"), 1, language)  # Two lines fit every game's window.
                        self.assertNotIn("'", text, language)  # The games' charsets only have ’.

    def test_refusal_lines_are_no_longer_than_the_games_other_messages(self):
        for game, bank in BANKS.items():
            for language in LANGUAGES:
                limit = max(len(line) for ident, values in bank.items() if ident not in NOT_MESSAGES and ident not in REFUSALS
                            for line in values[language].split("\n"))
                for ident in REFUSALS:
                    for line in bank[ident][language].split("\n"):
                        with self.subTest(game=game, language=language, line=line):
                            self.assertLessEqual(len(line), limit)


if __name__ == "__main__":
    unittest.main()
