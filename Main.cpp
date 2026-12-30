#include <JuceHeader.h>
using namespace juce;

struct PluginWindow : DocumentWindow {
    std::function<void()> onClose;
    PluginWindow (AudioPluginInstance& p) : DocumentWindow (p.getName(), Colours::black, closeButton) {
        AudioProcessorEditor* e = p.hasEditor() ? p.createEditorIfNeeded() : nullptr;
        if (e == nullptr) e = new GenericAudioProcessorEditor (p);
        setUsingNativeTitleBar (true); setContentOwned (e, true); centreWithSize (getWidth(), getHeight()); setVisible (true);
    }
    void closeButtonPressed() override { setVisible (false); }
};

struct Slot { std::unique_ptr<AudioPluginInstance> plugin; std::unique_ptr<PluginWindow> window; std::unique_ptr<XmlElement> saved; TextButton button; };
struct Tone { Slot slot[3]; TextButton select, learn { "Learn" }; Label name; Slider level; std::atomic<float> gain { 0.8f }; std::atomic<int> key { -1 }; float last = 0.8f; };
static const char* slotNames[] = { "Instrument", "EQ", "Effect" };

class Main : public Component, private AudioIODeviceCallback, private MidiInputCallback, private Timer {
public:
    Main() {
        addDefaultFormatsToManager (formats);
        for (auto* c : std::initializer_list<Component*> { &setup, &panic, &save, &channel, &mic, &master, &micLabel, &masterLabel }) addAndMakeVisible (c);
        channel.addItem ("All channels", 17);
        for (int c = 1; c <= 16; ++c) channel.addItem ("Channel " + String (c), c);
        channel.setSelectedId (1);
        channel.onChange = [this] { playChannel = channel.getSelectedId(); };
        initSlider (mic, 0.0); initSlider (master, 0.8);
        mic.onValueChange = [this] { micGain = (float) mic.getValue(); };
        master.onValueChange = [this] { masterGain = (float) master.getValue(); };
        setup.onClick = [this] { showSetup(); };
        panic.onClick = [this] { panicFlag = true; };
        save.onClick = [this] { saveAll(); };
        for (int i = 0; i < 8; ++i) {
            auto& t = tones[i];
            t.select.setButtonText (String (i + 1)); t.select.onClick = [this, i] { active = i; };
            t.name.setText ("Tone " + String (i + 1), dontSendNotification); t.name.setEditable (true);
            t.learn.onClick = [this, i] { learning = i; };
            initSlider (t.level, 0.8); t.level.onValueChange = [&t] { t.gain = (float) t.level.getValue(); };
            for (auto* c : std::initializer_list<Component*> { &t.select, &t.name, &t.learn, &t.level }) addAndMakeVisible (c);
            for (int s = 0; s < 3; ++s) {
                auto& b = t.slot[s].button; b.setButtonText (String ("+ ") + slotNames[s]);
                b.onClick = [this, i, s] { slotMenu (i, s); }; addAndMakeVisible (b);
            }
        }
        auto xml = parseXML (file());
        std::unique_ptr<XmlElement> dev;
        if (xml != nullptr) if (auto* d = xml->getChildByName ("DEVICESETUP")) dev = std::make_unique<XmlElement> (*d);
        devices.initialise (2, 2, dev.get(), true);
        if (xml != nullptr) loadAll (*xml);
        devices.addAudioCallback (this); devices.addMidiInputDeviceCallback ({}, this);
        setSize (980, 560); startTimerHz (15);
    }
    ~Main() override {
        saveAll();
        devices.removeMidiInputDeviceCallback ({}, this); devices.removeAudioCallback (this);
        for (auto& t : tones) for (auto& s : t.slot) { s.window.reset(); s.plugin.reset(); }
    }
    void paint (Graphics& g) override { g.fillAll (Colour (0xff15181d)); }
    void resized() override {
        auto r = getLocalBounds().reduced (10);
        auto top = r.removeFromTop (40);
        setup.setBounds (top.removeFromLeft (150).reduced (3)); save.setBounds (top.removeFromLeft (80).reduced (3));
        panic.setBounds (top.removeFromLeft (90).reduced (3)); channel.setBounds (top.removeFromLeft (130).reduced (3));
        micLabel.setBounds (top.removeFromLeft (70)); mic.setBounds (top.removeFromLeft (170));
        masterLabel.setBounds (top.removeFromLeft (60)); master.setBounds (top);
        const int h = r.getHeight() / 8;
        for (auto& t : tones) {
            auto row = r.removeFromTop (h).reduced (0, 3);
            t.select.setBounds (row.removeFromLeft (60)); t.name.setBounds (row.removeFromLeft (130));
            for (auto& s : t.slot) s.button.setBounds (row.removeFromLeft (170).reduced (3, 0));
            t.learn.setBounds (row.removeFromLeft (80).reduced (3, 0)); t.level.setBounds (row);
        }
    }
private:
    static void initSlider (Slider& s, double v) { s.setRange (0.0, 1.0, 0.01); s.setValue (v); s.setTextBoxStyle (Slider::TextBoxRight, false, 45, 20); }
    static File file() {
        auto dir = File::getSpecialLocation (File::userApplicationDataDirectory).getChildFile ("StageKeys");
        dir.createDirectory(); return dir.getChildFile ("settings.xml");
    }
    double rate() { auto* d = devices.getCurrentAudioDevice(); return d ? d->getCurrentSampleRate() : 44100.0; }
    int block() { auto* d = devices.getCurrentAudioDevice(); return d ? d->getCurrentBufferSizeSamples() : 256; }

    bool load (Slot& s, const PluginDescription& desc, const String& state) {
        String error;
        auto p = formats.createPluginInstance (desc, rate(), block(), error);
        if (p == nullptr) { AlertWindow::showMessageBoxAsync (MessageBoxIconType::WarningIcon, desc.name, error); return false; }
        p->prepareToPlay (rate(), block());
        MemoryBlock m; if (m.fromBase64Encoding (state) && m.getSize() > 0) p->setStateInformation (m.getData(), (int) m.getSize());
        s.button.setButtonText (p->getName());
        s.window.reset();
        { const ScopedLock l (lock); s.plugin.swap (p); }
        s.saved.reset(); return true;
    }
    void slotMenu (int i, int n) {
        auto& s = tones[i].slot[n];
        VST3PluginFormat vst3;
        auto paths = vst3.searchPathsForPlugins (vst3.getDefaultLocationsToSearch(), true, false);
        PopupMenu list, menu;
        for (int k = 0; k < paths.size(); ++k) list.addItem (100 + k, File (paths[k]).getFileNameWithoutExtension());
        if (s.plugin != nullptr) { menu.addItem (1, "Open"); menu.addItem (2, "Remove"); }
        menu.addSubMenu ("Choose plugin", list);
        menu.showMenuAsync (PopupMenu::Options().withTargetComponent (s.button), [this, &s, n, paths] (int r) {
            if (r == 1 && s.plugin) { if (! s.window) s.window = std::make_unique<PluginWindow> (*s.plugin); s.window->setVisible (true); s.window->toFront (true); }
            if (r == 2) { s.window.reset(); std::unique_ptr<AudioPluginInstance> old; { const ScopedLock l (lock); old.swap (s.plugin); } s.button.setButtonText (String ("+ ") + slotNames[n]); }
            if (r >= 100) {
                VST3PluginFormat f; OwnedArray<PluginDescription> found;
                f.findAllTypesForFile (found, paths[r - 100]);
                if (! found.isEmpty()) load (s, *found[0], {});
            }
        });
    }
    void saveAll() {
        XmlElement x ("STAGEKEYS");
        x.setAttribute ("channel", channel.getSelectedId()); x.setAttribute ("mic", mic.getValue()); x.setAttribute ("master", master.getValue());
        if (auto d = devices.createStateXml()) x.addChildElement (d.release());
        for (int i = 0; i < 8; ++i) {
            auto& t = tones[i]; auto* e = x.createNewChildElement ("TONE");
            e->setAttribute ("index", i); e->setAttribute ("name", t.name.getText()); e->setAttribute ("level", t.level.getValue()); e->setAttribute ("key", t.key.load());
            for (int n = 0; n < 3; ++n) {
                auto& s = t.slot[n];
                if (s.plugin) {
                    auto* p = e->createNewChildElement ("SLOT"); p->setAttribute ("n", n);
                    MemoryBlock m; { const ScopedLock l (lock); s.plugin->getStateInformation (m); }
                    p->setAttribute ("state", m.toBase64Encoding());
                    p->addChildElement (s.plugin->getPluginDescription().createXml().release());
                } else if (s.saved) e->addChildElement (new XmlElement (*s.saved));
            }
        }
        x.writeTo (file());
    }
    void loadAll (const XmlElement& x) {
        channel.setSelectedId (x.getIntAttribute ("channel", 1));
        mic.setValue (x.getDoubleAttribute ("mic")); master.setValue (x.getDoubleAttribute ("master", 0.8));
        for (auto* e : x.getChildWithTagNameIterator ("TONE")) {
            auto& t = tones[jlimit (0, 7, e->getIntAttribute ("index"))];
            t.name.setText (e->getStringAttribute ("name"), dontSendNotification);
            t.level.setValue (e->getDoubleAttribute ("level", 0.8)); t.key = e->getIntAttribute ("key", -1);
            for (auto* p : e->getChildWithTagNameIterator ("SLOT")) {
                auto& s = t.slot[jlimit (0, 2, p->getIntAttribute ("n"))];
                PluginDescription d;
                if (p->getFirstChildElement() != nullptr && d.loadFromXml (*p->getFirstChildElement()) && ! load (s, d, p->getStringAttribute ("state")))
                    s.saved = std::make_unique<XmlElement> (*p);
            }
        }
    }
    void showSetup() {
        auto* c = new AudioDeviceSelectorComponent (devices, 0, 2, 2, 2, true, false, true, false);
        c->setSize (520, 520);
        DialogWindow::LaunchOptions o; o.content.setOwned (c); o.dialogTitle = "Audio / MIDI Setup"; o.launchAsync();
    }
    void timerCallback() override {
        for (int i = 0; i < 8; ++i) {
            tones[i].select.setColour (TextButton::buttonColourId, i == active ? Colours::orange : Colours::darkgrey);
            tones[i].learn.setButtonText (i == learning ? "Waiting..." : tones[i].key >= 0 ? "Learned" : "Learn");
        }
        if (dirty.exchange (false)) saveAll();
    }
    void handleIncomingMidiMessage (MidiInput*, const MidiMessage& m) override { collector.addMessageToQueue (m); }

    void audioDeviceAboutToStart (AudioIODevice* d) override {
        const ScopedLock l (lock);
        collector.reset (d->getCurrentSampleRate());
        const int n = d->getCurrentBufferSizeSamples();
        work.setSize (128, n); mix.setSize (2, n);
        for (auto& t : tones) for (auto& s : t.slot) if (s.plugin) s.plugin->prepareToPlay (d->getCurrentSampleRate(), n);
    }
    void audioDeviceStopped() override {}
    void audioDeviceIOCallbackWithContext (const float* const* in, int numIn, float* const* out, int numOut, int n, const AudioIODeviceCallbackContext&) override {
        ScopedNoDenormals noDenormals;
        const ScopedLock l (lock);
        MidiBuffer incoming, perTone[8];
        collector.removeNextBlockOfMessages (incoming, n);
        for (const auto meta : incoming) {
            auto m = meta.getMessage(); const int at = meta.samplePosition;
            if (playChannel != 17 && m.getChannel() != playChannel) continue;
            if (m.isController() && (m.getControllerNumber() == 0 || m.getControllerNumber() == 32)) { (m.getControllerNumber() == 0 ? msb : lsb) = m.getControllerValue(); continue; }
            if (m.isController() && m.getControllerNumber() == 7) continue;
            if (m.isProgramChange()) {
                const int key = msb * 16384 + lsb * 128 + m.getProgramChangeNumber();
                const int waiting = learning.exchange (-1);
                if (waiting >= 0) { for (auto& t : tones) if (t.key == key) t.key = -1; tones[waiting].key = key; active = waiting; dirty = true; }
                else for (int i = 0; i < 8; ++i) if (tones[i].key == key) active = i;
                continue;
            }
            if (m.isNoteOff() || m.isSustainPedalOn() || m.isSustainPedalOff()) for (auto& b : perTone) b.addEvent (m, at);
            else perTone[active].addEvent (m, at);
        }
        if (panicFlag.exchange (false))
            for (auto& b : perTone) for (int c = 1; c <= 16; ++c) { b.addEvent (MidiMessage::controllerEvent (c, 64, 0), 0); b.addEvent (MidiMessage::allNotesOff (c), 0); b.addEvent (MidiMessage::allSoundOff (c), 0); }
        mix.setSize (2, n, false, false, true); mix.clear();
        for (int i = 0; i < 8; ++i) {
            auto& t = tones[i];
            if (! t.slot[0].plugin) continue;
            work.setSize (128, n, false, false, true); work.clear();
            for (int s = 0; s < 3; ++s) if (auto* p = t.slot[s].plugin.get()) {
                const int ch = jlimit (2, 128, jmax (p->getTotalNumInputChannels(), p->getTotalNumOutputChannels()));
                if (s > 0) for (int c = 2; c < ch; ++c) work.clear (c, 0, n);
                AudioBuffer<float> view (work.getArrayOfWritePointers(), ch, n);
                MidiBuffer none;
                p->processBlock (view, s == 0 ? perTone[i] : none);
                if (p->getTotalNumOutputChannels() == 1) view.copyFrom (1, 0, view, 0, 0, n);
            }
            const float g = t.gain;
            for (int c = 0; c < 2; ++c) mix.addFromWithRamp (c, 0, work.getReadPointer (c), n, t.last, g);
            t.last = g;
        }
        if (numIn > 0) for (int c = 0; c < 2; ++c) mix.addFrom (c, 0, in[jmin (c, numIn - 1)], n, micGain);
        mix.applyGain (masterGain);
        for (int c = 0; c < numOut; ++c) {
            FloatVectorOperations::clear (out[c], n);
            if (c < 2) FloatVectorOperations::clip (out[c], mix.getReadPointer (c), -1.0f, 1.0f, n);
        }
    }

    AudioDeviceManager devices; AudioPluginFormatManager formats; MidiMessageCollector collector; CriticalSection lock;
    Tone tones[8]; AudioBuffer<float> work, mix;
    TextButton setup { "Audio / MIDI Setup" }, save { "Save" }, panic { "PANIC" };
    ComboBox channel; Slider mic, master; Label micLabel { {}, "Mic / Line" }, masterLabel { {}, "Master" };
    std::atomic<int> active { 0 }, learning { -1 }, playChannel { 1 };
    std::atomic<float> micGain { 0 }, masterGain { 0.8f };
    std::atomic<bool> panicFlag { false }, dirty { false };
    int msb = 0, lsb = 0;
};

struct App : JUCEApplication {
    struct Window : DocumentWindow {
        Window() : DocumentWindow ("StageKeys", Colour (0xff15181d), allButtons) { setUsingNativeTitleBar (true); setContentOwned (new Main(), true); setResizable (true, false); centreWithSize (getWidth(), getHeight()); setVisible (true); }
        void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
    };
    const String getApplicationName() override { return "StageKeys"; }
    const String getApplicationVersion() override { return "0.1"; }
    void initialise (const String&) override { window = std::make_unique<Window>(); }
    void shutdown() override { window.reset(); }
    std::unique_ptr<Window> window;
};
START_JUCE_APPLICATION (App)
