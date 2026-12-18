# LinkedIn-Artikel (Entwurf)

Typ: Field Note mit Launch-Anteil. Kernaussage: Die Reklamation im Service Desk ist kein Ticket, das man schließt, sondern
der billigste Sensor für eine Carrier-Entscheidung, wenn man sie mit den SAP-Fakten verbindet.

Hook-Varianten:
- (a) Reframing: „Wir schließen Reklamationen. Dabei sind sie die billigste Datenquelle für die nächste Carrier-Entscheidung.“
- (b) Zahl zuerst: „40 Reklamationen, 4 Minuten, 1 Entscheidung: 24.700 € Vertragsstrafen weniger im Quartal.“
- (c) Szene: „Kunde schreibt: ‚Lieferung kam zu spät.‘ Der Service Desk antwortet nach zwei Tagen. SAP wusste es nach einer Sekunde.“

---

## Titel: Die Reklamation ist kein Ticket. Sie ist ein Sensor.

Wir schließen Reklamationen. Dabei sind sie die billigste Datenquelle, die ein Unternehmen für seine nächste
Carrier-Entscheidung hat.

In den meisten Häusern läuft es so: Ein Kunde schreibt, dass seine Pumpen zu spät kamen. Der Service Desk legt in
ServiceNow ein Incident an, fragt per Mail in der Logistik nach, wartet, antwortet, schließt. Die Fakten liegen
währenddessen in SAP: welches Datum der Kunde wollte, wann die Ware das Werk verließ, welcher Spediteur fuhr, was der
Vertrag bei Verspätung kostet. Zwei Systeme, ein Vorgang, und dazwischen E-Mails.

Wir haben diese Lücke einmal durchgebaut, als ein SQL-Skript in DuckDB. Mit unseren Open-Source-Erweiterungen liest
DuckDB ServiceNow wie eine Datenbank (servicenow) und SAP über OData und RFC (ERPL). Prognose und Optimierung laufen in
derselben Sitzung (anofox_forecast, anofox_optimize). Die Daten stammen aus unserer SAP-Demo-Firma, einem generierten
Pumpenhersteller mit vier Spediteuren. Die Zahlen unten sind echte Ergebnisse dieses Laufs, keine Folien.

### 1. Jede Reklamation wird gegen SAP geprüft, bevor ein Mensch sie liest

40 Reklamationen, jeweils mit einer Lieferscheinnummer, einer Bestellnummer des Kunden oder ganz ohne Bezug. Das
Skript findet die Lieferung und schreibt die SAP-Fakten als Arbeitsnotiz ins Incident: Wunschtermin, Warenausgang,
Zustellung, Route, Spediteur, fällige Vertragsstrafe.

Das Ergebnis: 23 waren vom Spediteur verursacht, 9 vom Werk (der Warenausgang kam schon zu spät), 4 sind Schadensfälle, 3
widerlegt SAP (die Lieferung war pünktlich; das Incident wird mit Begründung gelöst), eine hat keinen Bezug.

Der eigentliche Erkenntnisgewinn steckt in der zweiten Zeile. Nicht jede Verspätung ist Sache des Spediteurs. Über
zwei Jahre kamen 8.996 Lieferungen später als gewünscht; der Spediteur verlor Zeit bei 4.623, das Werk bei 6.227. Wer
nur die Reklamationen zählt, verhandelt mit dem falschen Partner.

### 2. Der Spediteur wird in Euro bewertet, nicht in Bauchgefühl

Pro Spediteur: gezahlte Fracht gegen die Vertragsstrafen, die er allein verursacht hat, mit den bestätigten
Reklamationen als Beleg. In den letzten zwölf Wochen kam ein Spediteur auf 38 % verspätete Ladungen und 13 Cent Strafe je
Euro Fracht. Der nächstbeste lag bei 3 Cent.

Die Daten enthielten sogar ein natürliches Experiment: Auf einer Inlandsroute wurde vor 13 Wochen der Spediteur
gewechselt. Die Verspätungsquote fiel von 31 % auf 7 %, auf den Routen ohne Wechsel blieb sie bei 27–30 %.

### 3. Prognostiziert wird, was sich prognostizieren lässt

Das Liefervolumen je Route für das nächste Quartal: AutoETS, gegen die letzten 13 Wochen geprüft, 9 % Fehler auf den
großen Routen, besser als der einfache Durchschnitt.

Die Verspätungsquoten haben wir bewusst nicht prognostiziert. Verspätungen kommen in Schüben: wochenlang pünktlich,
dann ein Drittel einer Woche zu spät. Ein Zeitreihenmodell auf Wochenquoten landet auf dem Niveau der letzten Wochen
und sagte einem Spediteur mit 4,6 % Verspätung 0 % voraus. Gezählt über 26 Wochen ist die ehrlichere Zahl.

### 4. Zwei Entscheidungen, beide ein Rucksackproblem

Fürs Quartal: Welche Kundenströme wechseln vom unzuverlässigen Spediteur zu den freien Kapazitäten der zuverlässigen?
Wert ist die vermiedene Vertragsstrafe plus Frachtdifferenz, Gewicht sind die Lieferungen pro Woche. Ergebnis: 18 von 49
Strömen, 23 Lieferungen pro Woche, 24.700 € Ersparnis im Quartal. Die übrigen 31 lohnen sich nicht. Kunden ohne
Strafklausel kosten beim Wechsel nur Fracht.

Für diese Woche: Ein zuverlässiger Lkw hat 12 t frei, 103 offene Lieferungen warten. Wer fährt mit? Hier entscheidet
nicht der Algorithmus, sondern die Strategie. Mit Simons vier Strategien nebeneinander:

- Strafen vermeiden: 5.204 € vermiedene Strafe, 48 Lieferungen für Platin- und Gold-Kunden
- Loyalität: 4.891 €, 54 Lieferungen für die besten Kunden
- Profit: 184.000 € Warenwert, aber nur 1.421 € vermiedene Strafe
- Gleich verteilen: 14 Kunden je eine Lieferung, 448 €

Vier vertretbare Antworten. Die Wahl ist eine Managemententscheidung, keine Rechenaufgabe.

### 5. Die Entscheidung geht dorthin zurück, wo der Prozess lebt

Der Vorschlag landet als Problem in ServiceNow: Route, Spediteur, Ströme, erwartete Ersparnis, die Optionen für den
Lkw dieser Woche und die bestätigten Reklamationen als Beleg. Der Disponent zeichnet ab. In SAP schreibt das Skript
nichts.

Der ganze Kreislauf läuft in vier Minuten, drei davon für das Lesen aus SAP.

### Was ich daraus mitnehme

Der Wert liegt nicht in der Prognose und nicht im Optimierer. Er liegt darin, dass Reklamation, Beleg und Entscheidung
im selben Datenfluss stehen. Dann wird aus „Kunde ist verärgert“ eine Zahl in Euro und aus der Zahl ein Vorschlag, den
jemand unterschreiben kann.

Die Reklamation ist kein Ticket, das man schließt. Sie ist ein Sensor, den man auswertet.

Wie entscheidet ihr heute, ob eine Verspätung beim Spediteur oder im eigenen Werk entstanden ist, und wer bekommt
dann die Rechnung?

#DuckDB #SAP #ServiceNow #Logistik

---

## Erster Kommentar

Das komplette Beispiel mit allen SQL-Schritten und der echten Ausgabe:
https://github.com/DataZooDE/duckdb-servicenow/tree/main/examples/shipment-ncr
Die Daten stammen aus einer generierten Demo-Firma, kein Kunde. Die Erweiterungen sind Open Source und über das
DuckDB-Community-Repository installierbar.

## Visual

Diagramm-Karte, 1200x1200. Überschrift: „Reklamation rein, unterschriftsreifer Vorschlag raus“. Fünf Kästen von
links nach rechts: ServiceNow-Incident → SAP-Check (OData + RFC) → Euro je Spediteur → Prognose + Rucksack →
ServiceNow-Problem zur Freigabe. Darunter die vier Lkw-Strategien als kleine Tabelle (Strafe vermieden, Platin/Gold).
Quellenzeile: „Demo-Daten, generierter Pumpenhersteller, Lauf vom 18.12.2026“.

## Tags

- Simon (Supplier-Risk-Agent, dessen vier Allokationsstrategien hier verwendet werden), nur wenn er einverstanden ist.

## Erwartbarer Einwand und Antwort

„Das ist Demo-Datenmaterial, in echten Daten ist der Zusammenhang nie so sauber.“
Antwort: Richtig, deshalb trennt das Skript Werk und Spediteur und zählt widerlegte Reklamationen mit. Die Methode
braucht keine sauberen Daten, sondern Warenausgang, Zustellnachweis und Wunschtermin, und die stehen in jedem SAP.
