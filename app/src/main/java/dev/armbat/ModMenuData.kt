package dev.armbat

/** What the mod menu can offer: names on the left, the game's own names on the right (see _packRes/metatypes.gmap, checkpoints.gmap, Missions.gmap). */
internal object ModMenuData {
    val vehicles = listOf(
        "Cars" to listOf(
            "Lamborghini style" to "Lambo", "Berlin V8" to "CoupeV8", "Muscle car" to "Plymouth", "Tawny" to "Tawny", "Froggy" to "Froggy",
            "Laufer" to "Laufer", "Hummer style" to "Homm", "Limousine" to "Limo", "Pickup" to "Pickup", "Buggy" to "Buggy", "Van" to "Van",
            "Taxi" to "Taxi", "Quad bike" to "ATV", "Vamp" to "Vamp", "Voodoo car" to "MadMax", "Monster truck" to "MonsterTruck",
        ),
        "Service and heavy" to listOf(
            "Police car" to "CopCar", "SWAT van" to "SWATVan", "Ambulance" to "Ambulance", "City bus" to "Autobus",
            "Delivery truck" to "SmallTruck", "Tank" to "Tank", "Gang tank" to "TankAssn",
        ),
        "Two wheels" to listOf("Sport bike" to "Kawasaki", "Dirt bike" to "DirtBike", "Scooter" to "Scooter"),
        "Boats (stand by the water)" to listOf(
            "Jet ski" to "SeaDoo", "Speedboat" to "Boat", "Police boat" to "CopBoat", "Yacht boat" to "Yacht",
        ),
        "Air" to listOf(
            "Jetpack" to "Jetpack", "News helicopter" to "Helicopter", "Police helicopter" to "PoliceCopter", "Army helicopter" to "ArmyCopter",
            "Small plane" to "Airplane", "Fighter plane" to "Huntingplane", "Private jet" to "Jetplane", "Seaplane" to "Seaplane",
        ),
    )

    val weapons = listOf(
        "Close range" to listOf(
            "Metal bat" to "AluBat", "Nail bat" to "NailBat", "Machete" to "Machete", "Sword" to "SacrificialBlade",
            "Chainsaw" to "Chainsaw",
        ),
        "Pistols and Uzis" to listOf(
            "Beretta" to "Beretta", "Two Berettas" to "DoubleBeretta", "Desert Eagle" to "DEagle",
            "Two Desert Eagles" to "DoubleDEagle", "Gold Desert Eagle" to "DEagleGold", "Two gold Desert Eagles" to "DoubleDEagleGold",
            "Uzi" to "Uzi", "Two Uzis" to "DoubleUzi", "Gold Uzi" to "UziGold", "Two gold Uzis" to "DoubleUziGold",
        ),
        "Rifles and shotguns" to listOf(
            "AK-47" to "AK47", "Gold AK-47" to "AK47Gold", "M16" to "M16", "LAPA" to "LAPA", "Shotgun" to "Shotgun",
            "Sawn-off shotgun" to "SawedShotgun", "Two sawn-offs" to "DoubleSawedShotgun", "Sniper" to "Sniper", "Crossbow" to "CrossBow",
        ),
        "Heavy" to listOf(
            "Minigun" to "Minigun", "RPG" to "RPG", "Gold RPG" to "RPGGold", "Anti-tank sniper" to "AntiTankSniper",
            "Flamethrower" to "FlameThrower",
        ),
        "Thrown and odd" to listOf(
            "Grenade" to "GrenadeLauncher", "Molotov" to "MolotovCocktail", "Voodoo doll" to "VoodooDoll", "Football" to "Football",
        ),
    )

    val people = listOf(
        "Story characters" to listOf(
            "Ana" to "Ana", "Larissa" to "Larissa", "Pilar" to "Pilar", "Fumo" to "Fumo", "Marcelo" to "Marcelo", "Andreas" to "Andreas",
            "Magro" to "Magro", "Narco" to "Narco", "Medeiros" to "Medeiros", "Alvarez" to "Alvarez", "Peralta" to "Peralta", "Vilanova" to "Vilanova",
        ),
        "Fighters" to listOf(
            "SWAT officer" to "SWAT", "Assassino, big" to "AssnBig00", "Assassino" to "AssnMid00", "Syndicate, big" to "SyndBig00", "Syndicate" to "SyndMid00",
            "Disciple, big" to "DispBig00", "Disciple" to "DispMid00", "Man in black" to "MIB1",
        ),
        "City" to listOf(
            "Beach girl" to "BeachGirl01", "Tourist" to "Tourist01", "Business man" to "BusinessMan01", "Hipster" to "HipsterMale01", "Doctor" to "Doctor",
            "Nurse" to "Nurse", "Lifeguard" to "Lifeguard", "Drunk man" to "DrunkMan00", "Bus driver" to "BusDriver",
        ),
        "Zombies" to listOf(
            "Zombie man" to "ZombieMale00", "Zombie man 2" to "ZombieMale01", "Zombie woman" to "ZombieFemale01", "Zombie woman 2" to "ZombieFemale02",
        ),
    )

    /** What spawned people carry. */
    val guns = listOf(
        "Their own" to "", "Pistol" to "Beretta", "Uzi" to "Uzi", "AK-47" to "AK47", "Shotgun" to "Shotgun", "Sniper" to "Sniper",
        "RPG" to "RPG", "Minigun" to "Minigun", "Machete" to "Machete",
    )

    val guards = listOf(
        "Assassino" to "AssnMid00", "Assassino, big" to "AssnBig00", "SWAT officer" to "SWAT", "Syndicate, big" to "SyndBig00",
        "Disciple, big" to "DispBig00", "Man in black" to "MIB1", "Fumo" to "Fumo_Combat", "Zombie" to "ZombieMale00",
    )

    /** door = the game's own door: he goes through it, wherever he is. */
    class Place(val name: String, val x: Float, val y: Float, val z: Float, val door: String? = null)

    val places = listOf(
        "Inside" to listOf(
            Place("Nightclub", 22837f, -39564f, 433f, "CheckpointInteriorNightClub_Enter"),
            Place("Bank", 26647f, 50544f, 504f, "CheckpointInteriorBank_Enter"),
            Place("Meth lab", 1878f, 9878f, 4443f, "CheckpointInteriorMethLab_Enter"),
            Place("Morgue", 33463f, -4462f, 454f, "CheckpointInteriorMorgue_Enter"),
            Place("Favela house", 7074f, 12265f, 1244f, "CheckpointSafeHouseFavela_Enter"),
            Place("Larissa's house", -15f, 65202f, 714f, "CheckpointSafeHouseLarissa_Enter"),
            Place("Penthouse", -16517f, -49987f, 315f, "CheckpointSafeHousePenthouse_Enter"),
            Place("Yacht", 42759f, -23951f, 305f, "CheckpointSafeHouseYacht_Enter"),
        ),
        "Weapons" to listOf(
            Place("Weapons, downtown", 40231f, -18097f, 148f), Place("Weapons, favela", 17618f, 14932f, 617f),
            Place("Weapons, south", -34758f, -32594f, 987f), Place("Weapons, stadium", -40154f, 19851f, 1883f),
        ),
        "Clothes" to listOf(
            Place("Sports shop", -32709f, 27677f, 1515f), Place("Value shop", -531f, 41668f, 775f),
            Place("Surfer shop", -12387f, -50653f, 277f), Place("Trendy shop", 41847f, -14675f, 139f),
        ),
        "Cars" to listOf(
            Place("Repair shop 1", 11761f, -37408f, 138f), Place("Repair shop 2", -36180f, -36630f, 1123f), Place("Repair shop 3", -22325f, 35139f, 1142f),
            Place("Car rental, east", 39561f, 36816f, 395f), Place("Car rental, south", -29988f, -42991f, 656f),
        ),
        "Landmarks" to listOf(
            Place("Sambadrome", 3906f, 25389f, 715f), Place("Sugarloaf, foot", 41474f, -37636f, 603f), Place("Sugarloaf, middle", 50621f, -32112f, 4430f),
            Place("Sugarloaf, top", 63109f, -32560f, 8908f), Place("Stadium", -40154f, 19851f, 1883f), Place("Globolube building", 44910f, 32167f, 291f),
            Place("Rooftop, west", -30267f, 23530f, 1802f), Place("Hilltop village", -7187f, 2268f, 8969f), Place("Mountain ramp", -47980f, -10411f, 8723f),
            Place("Mountain cabin", -32956f, 483f, 7739f), Place("Favela, upper", 1878f, 9878f, 4443f), Place("Graveyard", 18744f, -17664f, 1100f),
        ),
        "Travel" to listOf(
            Place("Airport, gate", 60411f, 17086f, 183f), Place("Airport, runway", 62770f, 25709f, 200f), Place("Airport, far end", 64732f, 33753f, 184f),
            Place("Metro line", -35775f, 52487f, 910f), Place("Bus station", -5225f, 51065f, 690f), Place("Harbour yard", 47612f, 69161f, 452f),
            Place("Aircraft carrier", 52297f, 74831f, 857f), Place("Helipad, airport", 66427f, 16508f, 215f),
            Place("Helipad, hospital roof", 35191f, -4663f, 3156f), Place("Helipad, east", 43893f, 41715f, 271f), Place("Helipad, south", -25928f, -36419f, 340f),
        ),
        "City" to listOf(
            Place("Police station", 35010f, -22083f, 275f), Place("Nightclub, street", 22837f, -39164f, 433f), Place("Bank, street", 26647f, 50144f, 504f),
            Place("TV studio", 38492f, -20740f, 169f), Place("Refinery", -43872f, 65267f, 1384f), Place("Copacabana", -16674f, -50675f, 309f),
            Place("South beach", -18907f, -54484f, 240f),
        ),
        "Hospitals and food" to listOf(
            Place("Hospital, downtown", 34789f, -7291f, 430f), Place("Hospital, south", -3585f, -46773f, 732f), Place("Hospital, west", -22401f, 21272f, 1963f),
            Place("Burger, north", 24978f, 50332f, 540f), Place("Burger, south-west", -36699f, -52521f, 521f), Place("Burger, centre", -4637f, 19216f, 722f),
            Place("Burger, east", 42077f, -7704f, 200f), Place("Burger, west", -26352f, 35505f, 1540f),
        ),
        "Stunt ramps" to listOf(
            Place("Ramp 1", -26487f, -25825f, 563f), Place("Ramp 2", 41771f, 55342f, 222f), Place("Ramp 3", -47980f, -10411f, 8723f),
            Place("Ramp 4", -45775f, 37926f, 1575f), Place("Ramp 5", 9457f, 64563f, 561f), Place("Ramp 6", 662f, 64378f, 1929f),
            Place("Ramp 7", -21130f, 14417f, 5893f), Place("Ramp 8", -8657f, 57573f, 625f), Place("Ramp 9", -19961f, 41567f, 2412f),
            Place("Ramp 10", -22384f, 64246f, 539f), Place("Ramp 11", 51698f, 5690f, 293f), Place("Ramp 12", -27354f, -29906f, 481f),
        ),
        "Race starts" to listOf(
            Place("Dirt race, south", 31723f, -38722f, 537f), Place("Dirt race, mountain", -7187f, 2268f, 8969f), Place("Easy race, east", 47384f, -36771f, 155f),
            Place("Easy race, west", -26021f, 36686f, 1537f), Place("Easy race, centre", 33707f, 7509f, 285f), Place("Easy race, stadium", -26311f, 21751f, 1948f),
            Place("Speed race, north", 28123f, 23846f, 555f), Place("Speed race, coast", 37820f, -26868f, 114f), Place("Speed race, south-west", -35541f, -39243f, 1330f),
            Place("Time race, airport side", 61679f, 63206f, 218f),
        ),
    )

    private val chapters = mapOf(1 to "Chapter 1", 2 to "Chapter 2", 3 to "Chapter 3", 4 to "Chapter 4", 5 to "Chapter 5")
    private class M(val id: Int, val chapter: Int, val side: Boolean, val title: String)
    private val story = listOf(
        M(1, 1, false, "Cash Flow"), M(2, 1, false, "Dead Ringer"), M(3, 1, false, "One Last Job"),
        M(5, 2, false, "Prosecutors Will Be Violated"), M(6, 2, false, "Junk in the Trunk"), M(7, 2, false, "Funky Junkie"), M(8, 2, false, "Cruiser Bruiser"),
        M(9, 2, false, "Bunch of DICS"), M(10, 2, true, "Hot Cocoa"), M(11, 2, true, "Escort Service"), M(12, 2, true, "Sex Drive"),
        M(13, 2, true, "Dusk of the Dead"), M(14, 2, true, "Hit Me One More Time"), M(15, 2, true, "Withdrawal Fee"),
        M(16, 3, false, "Payback's a Bitch"), M(17, 3, false, "Federal Angel"), M(18, 3, false, "Heroin Heroine"), M(19, 3, false, "To Kilo, Mocked and Burned"),
        M(20, 3, false, "Tank Goodness"), M(21, 3, true, "Sex in the City"), M(22, 3, true, "Lube Strike"), M(23, 3, true, "Public Relations"),
        M(25, 3, true, "Dust Bust Discussed"), M(26, 3, true, "Assassinos Airlines"), M(27, 3, true, "Laundered Lingerie"), M(28, 3, true, "Flight 36DD to Rio"),
        M(29, 4, false, "The Inquisition"), M(30, 4, false, "Witness Relocation"), M(31, 4, false, "Making a Big Meth Take"), M(32, 4, false, "An Affair to Dismember"),
        M(33, 4, false, "Cause of Death"), M(34, 4, true, "Travel Agent"), M(35, 4, true, "Too Soon?"), M(36, 4, true, "Murder Simulator"),
        M(37, 4, true, "A Woman Scorned"), M(38, 4, true, "Pink Panty Pics"), M(39, 4, true, "Better Dead Than Fed"),
        M(40, 5, false, "Flower Power"), M(41, 5, false, "Grave New World"), M(42, 5, false, "Single Bullet Theory"), M(43, 5, false, "War for Territory"),
        M(44, 5, false, "A Hex on My Ex"), M(45, 5, true, "Fight Fire with Firepower"), M(46, 5, true, "Exit Strategy"), M(47, 5, true, "Get to da Choppah"),
        M(48, 5, true, "Beach Blanket Bloodbath"), M(49, 5, true, "Crushed by an Angel"), M(50, 5, true, "National Insecurity"), M(51, 5, true, "Isle of Magro"),
        M(52, 5, true, "Famous Last Words"),
    )
    val missions: List<Pair<String, List<Pair<String, Int>>>> =
        chapters.map { (n, name) -> name to story.filter { it.chapter == n }.map { (if (it.side) it.title + " (side)" else it.title) to it.id } } + listOf(
            "Races" to listOf(
                "Move That Sugar" to 53, "Dirt from Ipanema" to 54, "Holy Driver" to 55, "The Fast Run" to 56, "Engines On" to 57, "Monumental Drift" to 58,
                "Time Is Money" to 59, "Speed and Splash" to 60, "The Yacht, the Club, the Girls" to 61, "Speedway to Heaven" to 62,
                "Tearing Down the Tarmac" to 63, "Rubber Tracing" to 64,
            ),
            "Extra jobs" to listOf(
                "Bank robbery, easy" to 65, "Bank robbery, medium" to 66, "Bank robbery, hard" to 67, "Hijack the drug deal, easy" to 68,
                "Hijack the drug deal, medium" to 69, "Hijack the drug deal, hard" to 70, "Steal the drugs, easy" to 71, "Steal the drugs, medium" to 72,
                "Steal the drugs, hard" to 73, "Zombie hordes" to 74, "Steal the jetpack 1" to 75, "Steal the jetpack 2" to 76, "Steal the jetpack 3" to 77,
            ),
        )
}
