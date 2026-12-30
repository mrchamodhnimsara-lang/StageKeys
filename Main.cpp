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
struct Tone { Slot slot[3]; TextButton select, learn { "Learn" }; Label name; Slider level; std::atomic<float> gain { 0.8f }; std::atomic<int> key { -1 }; float last = 0.8f;
    Slider knob[6]; std::atomic<float> val[6]; IIRFilter eq[2][3]; Reverb reverb; AudioBuffer<float> echo; int pos = 0; };
static const int numTones = 32;
static const char* knobNames[] = { "HIGH", "MID", "LOW", "DELAY", "TIME", "REVERB" };
static const char* slotNames[] = { "Instrument", "FX 1", "FX 2" };

class Main : public Component, private AudioIODeviceCallback, private MidiInputCallback, private Timer {
public:
    Main() {
        addDefaultFormatsToManager (formats);
        for (auto* c : std::initializer_list<Component*> { &setup, &panic, &save, &newProject, &openProject, &saveAs, &channel, &mic, &master, &micLabel, &masterLabel }) addAndMakeVisible (c);
        channel.addItem ("All channels", 17);
        for (int c = 1; c <= 16; ++c) channel.addItem ("Channel " + String (c), c);
        channel.setSelectedId (1);
        channel.onChange = [this] { playChannel = channel.getSelectedId(); };
        initSlider (mic, 0.0); initSlider (master, 0.8);
        mic.onValueChange = [this] { micGain = (float) mic.getValue(); };
        master.onValueChange = [this] { masterGain = (float) master.getValue(); };
        auto& lf = getLookAndFeel();
        lf.setColour (TextButton::buttonColourId, Colour (0xff252b36));
        lf.setColour (Slider::thumbColourId, Colour (0xff00d1c1));
        lf.setColour (Slider::rotarySliderFillColourId, Colour (0xff00d1c1));
        lf.setColour (Slider::trackColourId, Colour (0xff00796f));
        addAndMakeVisible (view);
        view.onClick = [this] { mixer = ! mixer; view.setButtonText (mixer ? "PLAY VIEW" : "MIXER"); refresh(); };
        for (int b = 0; b < 4; ++b) {
            banks[b].setButtonText (String ("BANK ") + String::charToString ((juce_wchar) ('A' + b)));
            banks[b].onClick = [this, b] { bank = b; refresh(); }; addAndMakeVisible (banks[b]);
        }
        setup.onClick = [this] { showSetup(); };
        panic.onClick = [this] { panicFlag = true; };
        save.onClick = [this] { saveAll(); };
        newProject.onClick = [this] { choose (0); };
        openProject.onClick = [this] { choose (1); };
        saveAs.onClick = [this] { choose (2); };
        for (int i = 0; i < numTones; ++i) {
            auto& t = tones[i];
            t.select.setButtonText (String::charToString ((juce_wchar) ('A' + i / 8)) + String (i % 8 + 1));
            t.select.onClick = [this, i] { active = i; };
            t.name.setText ("Tone " + String (i + 1), dontSendNotification); t.name.setEditable (true); t.name.setJustificationType (Justification::centred);
            t.name.setTooltip ("Click to rename");
            t.name.setFont (Font (FontOptions (16.0f, Font::bold)));
            t.name.setColour (Label::backgroundColourId, Colour (0xaa000000));
            t.name.setColour (Label::outlineColourId, Colour (0x8800d1c1));
            t.name.onTextChange = [this, i] { auto& n = tones[i].name; if (n.getText().trim().isEmpty()) n.setText ("Tone " + String (i + 1), dontSendNotification); dirty = true; };
            t.learn.onClick = [this, i] { learning = i; };
            initSlider (t.level, 0.8); t.level.setSliderStyle (Slider::LinearVertical); t.level.setTextBoxStyle (Slider::TextBoxBelow, false, 50, 18);
            t.level.onValueChange = [&t] { t.gain = (float) t.level.getValue(); };
            for (int k = 0; k < 6; ++k) {
                auto& kn = t.knob[k]; kn.setSliderStyle (Slider::RotaryHorizontalVerticalDrag); kn.setTextBoxStyle (Slider::NoTextBox, false, 0, 0); kn.setPopupDisplayEnabled (true, false, this);
                if (k < 3) kn.setRange (-12.0, 12.0, 0.5); else if (k == 4) kn.setRange (50.0, 1000.0, 1.0); else kn.setRange (0.0, 1.0, 0.01);
                const double def = k == 4 ? 350.0 : 0.0;
                kn.setValue (def, dontSendNotification); kn.setDoubleClickReturnValue (true, def); t.val[k] = (float) def;
                kn.onValueChange = [this, &t, k] { t.val[k] = (float) t.knob[k].getValue(); if (k < 3) updateEq (t); };
                addChildComponent (kn);
            }
            for (auto* c : std::initializer_list<Component*> { &t.select, &t.name, &t.learn, &t.level }) addChildComponent (c);
            for (int n = 0; n < 3; ++n) {
                auto& b = t.slot[n].button; b.setButtonText (String ("+ ") + slotNames[n]);
                b.onClick = [this, i, n] { slotMenu (i, n); }; addChildComponent (b);
            }
        }
        auto xml = parseXML (file());
        std::unique_ptr<XmlElement> dev;
        if (xml != nullptr) if (auto* d = xml->getChildByName ("DEVICESETUP")) dev = std::make_unique<XmlElement> (*d);
        devices.initialise (2, 2, dev.get(), true);
        current = File (xml != nullptr ? xml->getStringAttribute ("lastProject") : String());
        if (current.existsAsFile()) { if (auto project = parseXML (current)) loadAll (*project); }
        else { current = folder().getChildFile ("My Project.skproj"); if (xml != nullptr) loadAll (*xml); }
        devices.addAudioCallback (this); devices.addMidiInputDeviceCallback ({}, this);
        setSize (1100, 680); refresh(); startTimerHz (15);
    }
    ~Main() override {
        saveAll();
        devices.removeMidiInputDeviceCallback ({}, this); devices.removeAudioCallback (this);
        for (auto& t : tones) for (auto& s : t.slot) { s.window.reset(); s.plugin.reset(); }
    }
    void paint (Graphics& g) override {
        g.drawImageAt (back, 0, 0);
        g.setColour (Colour (0xff00d1c1)); g.setFont (13.0f);
        g.drawText ("Created by Chamod Nimsara", getLocalBounds().reduced (14, 6).removeFromBottom (18), Justification::centredRight);
        g.setColour (Colour (0xcc141926));
        for (int i = bank * 8; i < bank * 8 + 8; ++i) g.fillRoundedRectangle (card[i % 8].toFloat(), 10.0f);
        if (mixer) {
            g.setColour (Colours::lightgrey); g.setFont (11.0f);
            for (int i = bank * 8; i < bank * 8 + 8; ++i) for (int k = 0; k < 6; ++k) {
                auto b = tones[i].knob[k].getBounds();
                g.drawText (knobNames[k], b.getX(), b.getBottom() - 2, b.getWidth(), 14, Justification::centred);
            }
        }
    }
    void resized() override {
        drawBackground();
        auto r = getLocalBounds().reduced (10);
        r.removeFromBottom (18);
        auto top = r.removeFromTop (38);
        setup.setBounds (top.removeFromLeft (150).reduced (3));
        panic.setBounds (top.removeFromLeft (80).reduced (3)); channel.setBounds (top.removeFromLeft (130).reduced (3));
        micLabel.setBounds (top.removeFromLeft (70)); mic.setBounds (top.removeFromLeft (180));
        masterLabel.setBounds (top.removeFromLeft (60)); master.setBounds (top);
        auto bar = r.removeFromTop (44).reduced (0, 4);
        view.setBounds (bar.removeFromRight (140).reduced (3, 0));
        for (auto* b : { &saveAs, &save, &openProject, &newProject }) b->setBounds (bar.removeFromRight (90).reduced (3, 0));
        for (auto& b : banks) b.setBounds (bar.removeFromLeft (100).reduced (3, 0));
        for (int c = 0; c < 8; ++c)
            card[c] = mixer ? Rectangle<int> (r.getX() + c * r.getWidth() / 8, r.getY(), r.getWidth() / 8, r.getHeight()).reduced (4)
                            : Rectangle<int> (r.getX() + (c % 4) * r.getWidth() / 4, r.getY() + (c / 4) * r.getHeight() / 2, r.getWidth() / 4, r.getHeight() / 2).reduced (5);
        for (int i = 0; i < numTones; ++i) {
            auto& t = tones[i]; auto a = card[i % 8].reduced (8);
            if (mixer) {
                t.select.setBounds (a.removeFromTop (36)); t.name.setBounds (a.removeFromTop (22));
                for (int k = 0; k < 3; ++k) {
                    auto row = a.removeFromTop (62);
                    if (k < 3) { t.knob[k].setBounds (row.removeFromLeft (row.getWidth() / 2).withTrimmedBottom (12)); t.knob[k + 3].setBounds (row.withTrimmedBottom (12)); }
                }
                t.level.setBounds (a);
            } else {
                auto foot = a.removeFromBottom (36); auto fx = a.removeFromBottom (36); auto ins = a.removeFromBottom (40);
                t.select.setBounds (a.removeFromTop (a.getHeight() - 26)); t.name.setBounds (a);
                t.slot[0].button.setBounds (ins.reduced (0, 3));
                t.slot[1].button.setBounds (fx.removeFromLeft (fx.getWidth() / 2).reduced (2)); t.slot[2].button.setBounds (fx.reduced (2));
                t.learn.setBounds (foot.reduced (2));
            }
        }
    }
private:
    void drawBackground() {
        const int w = jmax (1, getWidth()), h = jmax (1, getHeight());
        back = Image (Image::ARGB, w, h, true);
        Graphics g (back);
        g.setGradientFill (ColourGradient (Colour (0xff2b1055), 0.0f, 0.0f, Colour (0xff06232e), (float) w, (float) h, false));
        g.fillAll();
        for (int k = 0; k < 4; ++k) {
            Path wave; const float base = h * (0.25f + 0.18f * k);
            wave.startNewSubPath (0.0f, base);
            for (int x = 0; x <= w; x += 8) wave.lineTo ((float) x, base + std::sin (x * 0.012f + k * 1.7f) * (24.0f + 8.0f * k));
            g.setColour (Colour::fromHSV (0.48f + 0.11f * k, 0.8f, 1.0f, 0.28f));
            g.strokePath (wave, PathStrokeType (2.5f));
        }
        for (int x = 0, i = 0; x < w; x += 28, ++i) {
            const int bar = 20 + (i * 37 % 90);
            g.setColour (Colour (0x3300d1c1)); g.fillRoundedRectangle ((float) x, (float) (h - 70 - bar), 20.0f, (float) bar, 5.0f);
            g.setColour (Colour (0x40ffffff)); g.fillRect (x, h - 64, 26, 64);
        }
        g.setColour (Colour (0xaa000000));
        for (int x = 20, i = 0; x < w; x += 28, ++i) if (i % 7 != 2 && i % 7 != 6) g.fillRect (x, h - 64, 16, 38);
    }
    static File folder() {
        auto dir = File::getSpecialLocation (File::userDocumentsDirectory).getChildFile ("StageKeys");
        dir.createDirectory(); return dir;
    }
    void choose (int mode) {
        const bool open = mode == 1;
        chooser = std::make_unique<FileChooser> (mode == 0 ? "New project name" : open ? "Open project" : "Save project as",
                                                 mode == 0 ? folder().getChildFile ("New Project.skproj") : current, "*.skproj");
        const int flags = FileBrowserComponent::canSelectFiles | (open ? FileBrowserComponent::openMode
                              : FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting);
        chooser->launchAsync (flags, [this, mode] (const FileChooser& fc) {
            auto f = fc.getResult();
            if (f == File()) return;
            if (mode != 1) f = f.withFileExtension ("skproj");
            if (mode == 2) { current = f; saveAll(); return; }
            std::unique_ptr<XmlElement> project;
            if (mode == 1) { project = parseXML (f); if (project == nullptr || ! project->hasTagName ("STAGEKEYS")) return; }
            saveAll();
            clearTones();
            current = f;
            if (project != nullptr) loadAll (*project);
            saveAll(); refresh();
        });
    }
    void clearTones() {
        panicFlag = true; learning = -1; active = 0; bank = 0;
        for (int i = 0; i < numTones; ++i) {
            auto& t = tones[i];
            for (int n = 0; n < 3; ++n) {
                auto& slot = t.slot[n]; slot.window.reset(); slot.saved.reset();
                std::unique_ptr<AudioPluginInstance> old; { const ScopedLock l (lock); old.swap (slot.plugin); }
                slot.button.setButtonText (String ("+ ") + slotNames[n]);
            }
            t.name.setText ("Tone " + String (i + 1), dontSendNotification);
            t.level.setValue (0.8, sendNotificationSync); t.key = -1;
            for (int k = 0; k < 6; ++k) t.knob[k].setValue (k == 4 ? 350.0 : 0.0, sendNotificationSync);
        }
    }
    void refresh() {
        for (int i = 0; i < numTones; ++i) {
            auto& t = tones[i]; const bool here = i / 8 == bank;
            t.select.setVisible (here); t.name.setVisible (here);
            for (auto& k : t.knob) k.setVisible (here && mixer);
            t.level.setVisible (here && mixer); t.learn.setVisible (here && ! mixer);
            for (auto& s : t.slot) s.button.setVisible (here && ! mixer);
        }
        resized(); repaint();
    }
    void updateEq (Tone& t) {
        const double sr = rate();
        auto g = [&t] (int k) { return Decibels::decibelsToGain (t.val[k].load()); };
        for (auto& ch : t.eq) {
            ch[0].setCoefficients (IIRCoefficients::makeHighShelf (sr, 5000.0, 0.7, g (0)));
            ch[1].setCoefficients (IIRCoefficients::makePeakFilter (sr, 1000.0, 0.8, g (1)));
            ch[2].setCoefficients (IIRCoefficients::makeLowShelf (sr, 200.0, 0.7, g (2)));
        }
    }
    void builtInFx (Tone& t, int n) {
        for (int c = 0; c < 2; ++c) for (auto& f : t.eq[c]) f.processSamples (work.getWritePointer (c), n);
        const int len = t.echo.getNumSamples();
        if (len > 0) {
            const int d = jlimit (1, len - 1, (int) (t.val[4] * 0.001f * sr));
            const float amt = t.val[3];
            for (int c = 0; c < 2; ++c) {
                auto* x = work.getWritePointer (c); auto* e = t.echo.getWritePointer (c);
                for (int j = 0; j < n; ++j) {
                    const int w = (t.pos + j) % len;
                    const float old = e[(w - d + len) % len];
                    e[w] = x[j] + old * 0.35f; x[j] += old * amt;
                }
            }
            t.pos = (t.pos + n) % len;
        }
        Reverb::Parameters p; p.roomSize = 0.65f; p.dryLevel = 0.5f; p.wetLevel = t.val[5] * 0.4f;
        t.reverb.setParameters (p);
        t.reverb.processStereo (work.getWritePointer (0), work.getWritePointer (1), n);
    }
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
                for (int i = 0; i < numTones; ++i) {
            auto& t = tones[i]; auto* e = x.createNewChildElement ("TONE");
            e->setAttribute ("index", i); e->setAttribute ("name", t.name.getText()); e->setAttribute ("level", t.level.getValue()); e->setAttribute ("key", t.key.load());
            for (int k = 0; k < 6; ++k) e->setAttribute ("k" + String (k), t.knob[k].getValue());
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
        if (! x.writeTo (current)) AlertWindow::showMessageBoxAsync (MessageBoxIconType::WarningIcon, "Save failed", current.getFullPathName());
        XmlElement app ("SETTINGS");
        app.setAttribute ("lastProject", current.getFullPathName());
        if (auto d = devices.createStateXml()) app.addChildElement (d.release());
        app.writeTo (file());
    }
    void loadAll (const XmlElement& x) {
        channel.setSelectedId (x.getIntAttribute ("channel", 1));
        mic.setValue (x.getDoubleAttribute ("mic")); master.setValue (x.getDoubleAttribute ("master", 0.8));
        for (auto* e : x.getChildWithTagNameIterator ("TONE")) {
            auto& t = tones[jlimit (0, numTones - 1, e->getIntAttribute ("index"))];
            t.name.setText (e->getStringAttribute ("name"), dontSendNotification);
            t.level.setValue (e->getDoubleAttribute ("level", 0.8)); t.key = e->getIntAttribute ("key", -1);
            for (int k = 0; k < 6; ++k) t.knob[k].setValue (e->getDoubleAttribute ("k" + String (k), t.knob[k].getValue()), sendNotificationSync);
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
        const int now = active;
        if (auto* w = getTopLevelComponent()) w->setName ("StageKeys - " + current.getFileNameWithoutExtension());
        if (now != shown) { shown = now; if (bank != now / 8) { bank = now / 8; refresh(); } }
        for (int b = 0; b < 4; ++b) banks[b].setColour (TextButton::buttonColourId, b == bank ? Colour (0xff00796f) : Colour (0xff252b36));
        for (int i = 0; i < numTones; ++i) {
            tones[i].select.setColour (TextButton::buttonColourId, i == now ? Colour (0xffff9f1c) : Colour (0xff343c4c));
            tones[i].learn.setButtonText (i == learning ? "Waiting..." : tones[i].key >= 0 ? "Learned" : "Learn");
        }
        if (dirty.exchange (false)) saveAll();
    }
    void handleIncomingMidiMessage (MidiInput*, const MidiMessage& m) override { collector.addMessageToQueue (m); }

    void audioDeviceAboutToStart (AudioIODevice* d) override {
        const ScopedLock l (lock);
        collector.reset (d->getCurrentSampleRate());
        const int n = d->getCurrentBufferSizeSamples();
        work.setSize (128, n); mix.setSize (2, n); sr = d->getCurrentSampleRate();
        for (auto& t : tones) { t.echo.setSize (2, (int) (sr * 1.1)); t.echo.clear(); t.pos = 0; t.reverb.setSampleRate (sr); updateEq (t); }
        for (auto& t : tones) for (auto& s : t.slot) if (s.plugin) s.plugin->prepareToPlay (d->getCurrentSampleRate(), n);
    }
    void audioDeviceStopped() override {}
    void audioDeviceIOCallbackWithContext (const float* const* in, int numIn, float* const* out, int numOut, int n, const AudioIODeviceCallbackContext&) override {
        ScopedNoDenormals noDenormals;
        const ScopedLock l (lock);
        MidiBuffer incoming, perTone[numTones];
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
                else for (int i = 0; i < numTones; ++i) if (tones[i].key == key) active = i;
                continue;
            }
            if (m.isNoteOff() || m.isSustainPedalOn() || m.isSustainPedalOff()) for (auto& b : perTone) b.addEvent (m, at);
            else perTone[active].addEvent (m, at);
        }
        if (panicFlag.exchange (false)) {
            for (auto& t : tones) { t.echo.clear(); t.reverb.reset(); }
            for (auto& b : perTone) for (int c = 1; c <= 16; ++c) { b.addEvent (MidiMessage::controllerEvent (c, 64, 0), 0); b.addEvent (MidiMessage::allNotesOff (c), 0); b.addEvent (MidiMessage::allSoundOff (c), 0); }
        }
        mix.setSize (2, n, false, false, true); mix.clear();
        for (int i = 0; i < numTones; ++i) {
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
            builtInFx (t, n);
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
    Tone tones[numTones]; Image back; TooltipWindow tips { this }; File current; std::unique_ptr<FileChooser> chooser; TextButton newProject { "New" }, openProject { "Open" }, saveAs { "Save As" }, view { "MIXER" }, banks[4]; Rectangle<int> card[8]; bool mixer = false; int bank = 0, shown = 0; double sr = 44100.0; AudioBuffer<float> work, mix;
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
