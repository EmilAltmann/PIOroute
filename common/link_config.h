#ifndef LINK_CONFIG_H
#define LINK_CONFIG_H

/**
 * @file link_config.h
 * @brief Gemeinsamer PIO-Taktteiler aller Firmwares.
 *
 * Gemeinsame Taktkonfiguration fuer alle Firmwares.
 *
 * Alle Boards MUESSEN denselben Wert verwenden. Der Handshake ist
 * zwar vollstaendig verriegelt (4-Phasen) und damit prinzipiell
 * taktunabhaengig, aber die STROBE-Pulse sind mit einer festen
 * Zyklenzahl kodiert (nop side 3 [3] = 4 Zyklen). Laeuft die
 * Gegenseite langsamer, faellt ein solcher Puls unter deren
 * Abtastschwelle und ein Bit geht verloren.
 *
 * Umrechnung (Systemtakt 125 MHz):
 *
 *   clkdiv    Zyklus      STROBE-Breite   erwartete Rate
 *   ------    --------    -------------   --------------
 *   250       2    us     8    us         ~900   pkt/s
 *    25       200  ns     800  ns         ~9000  pkt/s
 *    10       80   ns     320  ns         ~22000 pkt/s
 *     5       40   ns     160  ns         ~45000 pkt/s
 *     2       16   ns     64   ns         ~110000 pkt/s
 *     1       8    ns     32   ns         ~220000 pkt/s
 *
 * Die untere Grenze ergibt sich nicht aus der PIO, sondern aus der
 * Laufzeit ueber die Steckbruecken: Pad-Verzoegerung und der
 * zweistufige Eingangs-Synchronizer (2 Zyklen) kosten zusammen
 * bereits mehrere Zehn-Nanosekunden. Wird der STROBE-Puls kuerzer
 * als diese Summe, treten wieder verlorene Bits als 'timeouts' auf.
 *
 * Die Raten der Tabelle stammen aus der fruehen Zwei-Board-Vorstufe
 * (ein Link, kein Router). Im Wuerfel begrenzt bei clkdiv 1 die
 * Eingangsstufe eines Transitknotens auf rund 75 000 Pakete/s, weil
 * sie Empfang und Weitergabe nacheinander erledigt (DOKUMENTATION.md).
 *
 * Wer den Wert aendert, muss alle 16 Boards neu flashen und sollte
 * danach den Einzelpfad-Benchmark und einen Langzeitlauf fahren.
 */
#define LINK_CLKDIV 1.0f              /**< Taktteiler aller PIO-State-Machines */

#endif /* LINK_CONFIG_H */
