#include "recomp/scene_notice.h"

#include <array>

namespace n3::recomp {
namespace {

struct LanguageNotices {
  std::array<SceneNoticeText, static_cast<std::size_t>(SceneNotice::Count)> words;  // Indexed by SceneNotice.
  std::array<const char*, 4> hints;      // Indexed by SceneNoticeHint.
  const char* of;                        // As in "12 of 36".
};
// Indexed by settings::Language.
constexpr std::array<LanguageNotices, 5> kNotices{{
    {{{{"Preparing the Vulkan campaign",
        "This is only needed once. The game opens when it is done."},
       {"The Vulkan campaign could not be prepared",
        "Python 3.11 or later is needed on this system. Install it and open the game again."},
       {"The Vulkan campaign could not be prepared",
        "3 GB of free space are needed where the game is. Free some and try again."},
       {"The Vulkan campaign could not be prepared",
        "The game's files could not be read, or the result could not be saved. The log has the "
        "cause."},
       {"The Vulkan campaign could not start",
        "Files of the program are missing or damaged. The log has the cause. The game will close."},
       {"The Vulkan campaign could not start",
        "It needs Vulkan 1.3 and the graphics driver does not offer all of it. Update the driver. "
        "The game will close."},
       {"The mission could not be loaded",
        "The graphics card may be out of memory. Close other programs or lower the resolution. The "
        "log has the cause. The game will close."},
       {"The Vulkan campaign is damaged",
        "It will be prepared again the next time you open the game. The game will close now."}}},
     {{"B / Esc: exit", "Press again to exit", "A / Enter: try again     B / Esc: exit",
       "A / Enter: close the game"}},
     "of"},
    {{{{"Die Vulkan-Kampagne wird vorbereitet",
        "Das ist nur einmal nötig. Danach öffnet sich das Spiel."},
       {"Die Vulkan-Kampagne konnte nicht vorbereitet werden",
        "Auf diesem System wird Python 3.11 oder neuer benötigt. Bitte installieren und das Spiel "
        "erneut öffnen."},
       {"Die Vulkan-Kampagne konnte nicht vorbereitet werden",
        "Am Ort des Spiels werden 3 GB freier Speicher benötigt. Bitte Platz schaffen und erneut "
        "versuchen."},
       {"Die Vulkan-Kampagne konnte nicht vorbereitet werden",
        "Die Spieldateien waren nicht lesbar oder das Ergebnis konnte nicht gespeichert werden. Die "
        "Ursache steht im Protokoll."},
       {"Die Vulkan-Kampagne konnte nicht starten",
        "Programmdateien fehlen oder sind beschädigt. Die Ursache steht im Protokoll. Das Spiel "
        "wird geschlossen."},
       {"Die Vulkan-Kampagne konnte nicht starten",
        "Sie benötigt Vulkan 1.3, das der Grafiktreiber nicht vollständig bietet. Bitte den Treiber "
        "aktualisieren. Das Spiel wird geschlossen."},
       {"Die Mission konnte nicht geladen werden",
        "Möglicherweise fehlt Grafikspeicher. Bitte andere Programme schließen oder die Auflösung "
        "senken. Die Ursache steht im Protokoll. Das Spiel wird geschlossen."},
       {"Die Vulkan-Kampagne ist beschädigt",
        "Sie wird beim nächsten Öffnen des Spiels neu vorbereitet. Das Spiel wird jetzt "
        "geschlossen."}}},
     {{"B / Esc: beenden", "Zum Beenden erneut drücken",
       "A / Eingabe: erneut versuchen     B / Esc: beenden", "A / Eingabe: Spiel schließen"}},
     "von"},
    {{{{"Préparation de la campagne Vulkan",
        "Ce n'est nécessaire qu'une fois. Le jeu s'ouvrira ensuite."},
       {"La campagne Vulkan n'a pas pu être préparée",
        "Python 3.11 ou plus récent est nécessaire sur ce système. Installez-le et rouvrez le "
        "jeu."},
       {"La campagne Vulkan n'a pas pu être préparée",
        "Il faut 3 Go d'espace libre là où se trouve le jeu. Libérez de la place et réessayez."},
       {"La campagne Vulkan n'a pas pu être préparée",
        "Les fichiers du jeu n'ont pas pu être lus, ou le résultat n'a pas pu être enregistré. Le "
        "journal en indique la cause."},
       {"La campagne Vulkan n'a pas pu démarrer",
        "Des fichiers du programme manquent ou sont endommagés. Le journal en indique la cause. Le "
        "jeu va se fermer."},
       {"La campagne Vulkan n'a pas pu démarrer",
        "Il lui faut Vulkan 1.3, que le pilote graphique n'offre pas entièrement. Mettez-le à jour. "
        "Le jeu va se fermer."},
       {"La mission n'a pas pu être chargée",
        "La carte graphique manque peut-être de mémoire. Fermez d'autres programmes ou réduisez la "
        "résolution. Le journal en indique la cause. Le jeu va se fermer."},
       {"La campagne Vulkan est endommagée",
        "Elle sera préparée à nouveau à la prochaine ouverture du jeu. Le jeu va se fermer."}}},
     {{"B / Échap : quitter", "Appuyez encore pour quitter",
       "A / Entrée : réessayer     B / Échap : quitter", "A / Entrée : fermer le jeu"}},
     "sur"},
    {{{{"Preparando la campaña Vulkan",
        "Sólo hace falta una vez. El juego se abrirá al terminar."},
       {"No se ha podido preparar la campaña Vulkan",
        "Hace falta Python 3.11 o posterior en este sistema. Instálalo y vuelve a abrir el juego."},
       {"No se ha podido preparar la campaña Vulkan",
        "Hacen falta 3 GB libres donde está el juego. Libera espacio y vuelve a intentarlo."},
       {"No se ha podido preparar la campaña Vulkan",
        "No se han podido leer los archivos del juego o guardar el resultado. El registro dice la "
        "causa."},
       {"La campaña Vulkan no ha podido arrancar",
        "Faltan archivos del programa o están dañados. El registro dice la causa. El juego se "
        "cerrará."},
       {"La campaña Vulkan no ha podido arrancar",
        "Necesita Vulkan 1.3 y el controlador gráfico no lo ofrece completo. Actualízalo. El juego "
        "se cerrará."},
       {"No se ha podido cargar la misión",
        "Puede que falte memoria en la tarjeta gráfica. Cierra otros programas o baja la "
        "resolución. El registro dice la causa. El juego se cerrará."},
       {"La campaña Vulkan está dañada",
        "Se preparará otra vez la próxima vez que abras el juego. El juego se cerrará ahora."}}},
     {{"B / Esc: salir", "Pulsa otra vez para salir",
       "A / Intro: reintentar     B / Esc: salir", "A / Intro: cerrar el juego"}},
     "de"},
    {{{{"Preparazione della campagna Vulkan",
        "Serve solo una volta. Al termine si aprirà il gioco."},
       {"Impossibile preparare la campagna Vulkan",
        "Su questo sistema serve Python 3.11 o successivo. Installalo e riapri il gioco."},
       {"Impossibile preparare la campagna Vulkan",
        "Servono 3 GB liberi dove si trova il gioco. Libera spazio e riprova."},
       {"Impossibile preparare la campagna Vulkan",
        "Non è stato possibile leggere i file del gioco o salvare il risultato. La causa è nel "
        "registro."},
       {"Impossibile avviare la campagna Vulkan",
        "Mancano file del programma o sono danneggiati. La causa è nel registro. Il gioco si "
        "chiuderà."},
       {"Impossibile avviare la campagna Vulkan",
        "Richiede Vulkan 1.3 e il driver grafico non lo offre per intero. Aggiornalo. Il gioco si "
        "chiuderà."},
       {"Impossibile caricare la missione",
        "La scheda grafica potrebbe non avere abbastanza memoria. Chiudi altri programmi o riduci "
        "la risoluzione. La causa è nel registro. Il gioco si chiuderà."},
       {"La campagna Vulkan è danneggiata",
        "Verrà preparata di nuovo alla prossima apertura del gioco. Il gioco si chiuderà ora."}}},
     {{"B / Esc: esci", "Premi di nuovo per uscire",
       "A / Invio: riprova     B / Esc: esci", "A / Invio: chiudi il gioco"}},
     "di"},
}};

const LanguageNotices& In(settings::Language language) {
  return kNotices[static_cast<std::size_t>(language)];
}

}  // namespace

SceneNoticeText SceneNoticeWords(SceneNotice notice, settings::Language language) {
  return In(language).words[static_cast<std::size_t>(notice)];
}

std::string CampaignProgressText(int done, settings::Language language) {
  return std::to_string(done) + " " + In(language).of + " " + std::to_string(kCampaignMaps);
}

const char* SceneNoticeHintText(SceneNoticeHint hint, settings::Language language) {
  return In(language).hints[static_cast<std::size_t>(hint)];
}

std::optional<SceneNotice> NoticeOf(CampaignFault fault) {
  switch (fault) {
    case CampaignFault::None:
    case CampaignFault::Stopped:
      return std::nullopt;
    case CampaignFault::Python:
      return SceneNotice::NoPython;
    case CampaignFault::Space:
      return SceneNotice::NoSpace;
    case CampaignFault::Preparer:
      return SceneNotice::NotStarted;
    case CampaignFault::Data:
      break;
  }
  return SceneNotice::NotPrepared;
}

}  // namespace n3::recomp
