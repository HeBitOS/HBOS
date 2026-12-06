var desktopsArray = desktopsForActivity(currentActivity());
for (var j = 0; j < desktopsArray.length; j++) {
    var desktop = desktopsArray[j];
    desktop.wallpaperPlugin = "org.kde.image";
    desktop.currentConfigGroup = ["Wallpaper", "org.kde.image", "General"];
    desktop.writeConfig("Image", "file:///usr/share/wallpapers/Next/contents/images/1920x1080.png");
    desktop.writeConfig("FillMode", 2);
}

var panel = new Panel;
panel.location = "bottom";
panel.height = Math.round(gridUnit * 2.5);
var kickoff = panel.addWidget("org.kde.plasma.kickoff");
kickoff.currentConfigGroup = ["General"];
kickoff.writeConfig("favorites", ["preferred://browser", "minecraft-26.3.desktop", "hbos-installer.desktop", "org.kde.konsole.desktop"]);
kickoff.writeConfig("systemApplications", []);
var tasks = panel.addWidget("org.kde.plasma.icontasks");
tasks.currentConfigGroup = ["General"];
tasks.writeConfig("launchers", ["preferred://browser", "applications:minecraft-26.3.desktop", "applications:hbos-installer.desktop", "applications:org.kde.konsole.desktop"]);
panel.addWidget("org.kde.plasma.digitalclock");
