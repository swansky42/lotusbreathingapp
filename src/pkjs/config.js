module.exports = [
  {
    "type": "heading",
    "defaultValue": "Breath Reminders"
  },
  {
    "type": "toggle",
    "messageKey": "RemindersEnabled",
    "label": "Breath break reminders",
    "description": "Opens Lotus Breathwork on your watch at the interval below. If you ignore it, it closes on its own after about a minute. Reminders are skipped during Quiet Time.",
    "defaultValue": false
  },
  {
    "type": "select",
    "messageKey": "HapticFrequency",
    "label": "Reminder frequency",
    "defaultValue": "2",
    "options": [
      { "label": "Hourly",           "value": "0" },
      { "label": "Every 30 minutes", "value": "1" },
      { "label": "Every 15 minutes", "value": "2" }
    ]
  },
  {
    "type": "toggle",
    "messageKey": "HapticEnabled",
    "label": "Vibration",
    "description": "Gentle buzz for reminders and at the start and end of each breath.",
    "defaultValue": true
  },
  {
    "type": "heading",
    "defaultValue": "Breathing"
  },
  {
    "type": "select",
    "messageKey": "BreathPattern",
    "label": "Breathing pattern",
    "defaultValue": "0",
    "options": [
      { "label": "4-7-8 (Relaxing)",        "value": "0" },
      { "label": "5-5 (Balancing)",         "value": "1" },
      { "label": "Box 4-4-4-4 (Centering)", "value": "2" }
    ]
  },
  {
    "type": "heading",
    "defaultValue": "Appearance"
  },
  {
    "type": "toggle",
    "messageKey": "KeepLightOn",
    "label": "Keep backlight on",
    "description": "Keeps the screen lit while the app is open, so it's easy to see in the dark. Uses more battery. The light turns off when you leave the app.",
    "defaultValue": false
  },
  {
    "type": "select",
    "messageKey": "Palette",
    "label": "Color palette",
    "defaultValue": "0",
    "options": [
      { "label": "Bloom",  "value": "0" },
      { "label": "Sand",   "value": "1" },
      { "label": "Forest", "value": "2" },
      { "label": "Frost",  "value": "3" },
      { "label": "Ember",  "value": "4" }
    ]
  },
  {
    "type": "submit",
    "defaultValue": "Save Settings"
  }
];